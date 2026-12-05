# Peer runtime reference

This page is the reference for the fixed-shard **peer runtime**:
`gogo-server` in peer mode, the wide-identity server profile that runs
several VM domains per process and connects processes directly as peers.
It lists what is supported, every option, limit, error and metric, and the
environment it has actually been tested in. The narrative guide with
examples is [PEER_SERVER.md](../runtime/server/PEER_SERVER.md); design
records are under [plans/](plans/).

**Status: experimental.** The evidence below is functional, fault-injection,
sanitizer and short-run stability testing on two development machines and
a dedicated two-socket Linux server, plus short microbenchmarks. It is not a production-readiness or capacity
guarantee. The v1 star (`gogo/node` on boards, `gogo-sim --host-net`,
`gogo-server --star`, book chapter 20) is a separate profile and is unchanged.

Contents: [model](#model) · [program API](#program-api) ·
[errors](#what-programs-see-errors-and-outcomes) · [command line](#command-line) ·
[peer configuration](#peer-configuration-file) · [limits](#host-buffer-limits---limit) ·
[metrics](#metrics---stats-ms) · [lifecycle](#lifecycle-signals-and-rebuild) ·
[capacity](#capacity-and-memory-costs) · [kernel socket buffers](#kernel-socket-buffers) ·
[migration](#upgrade-and-migration) · [tested environment](#tested-environment) ·
[known limits](#known-limits)

## Model

- A **process** (one `gogo-server`) has a persistent **PeerID** (128-bit, in
  its state directory) and a fresh **PeerBoot** on every start.
- It runs 1..32 **domains**. Each domain is one VM owned by one OS thread
  (`gogo-dN`) with its own heap, Actors, mailboxes, ports and codec. A
  domain has a uint32 DomainID and a **DomainBoot** that grows on every
  restart of that domain. Actors never migrate between domains;
  `actor.Spawn` creates in the caller's domain.
- **I/O threads** own the sockets: one authenticated TCP connection per
  remote peer, carrying all domains of both processes. By default one
  thread (`gogo-io`) owns them all; with `--io-threads K` each of K threads
  (`gogo-io0` ..) owns its own connections from their first byte, so a
  server with many peers uses several cores, while one peer's traffic
  stays on one thread ([I/O threads](../runtime/server/PEER_SERVER.md#io-threads)).
  Domains of the same process talk through bounded in-memory queues.
- A **blocking pool** (`gogo-blocking`, 4 threads by default) runs host
  calls that block (today: host name resolution).
- An Actor address (PID) names the exact PeerID, PeerBoot, DomainID,
  DomainBoot and Actor incarnation. After a domain or process restart, old
  PIDs never reach the new instance.
- Delivery is **at most once** and **in order** per sender/receiver pair.
  Nothing is replayed after a failure; there is no exactly-once execution.
- Ordinary sends **never block**. A queue that cannot take a frame
  **fences** the whole peer session (or local domain pair): its Calls and
  watches fail with `NoConnection`, and it reconnects (fail-close).

## Program API

Programs must be built for target host, the default of `gogo build`
(the wide identity; book chapter 12, Targets). `gogo-server` refuses other
images.

### Actors across domains

`actor.Send`, `Call`/`Reply`, `Monitor`/`Demonitor`, `Link`/`Unlink`,
`Kill` and PID equality work on PIDs of other domains, local or remote,
with the same results (identical test transcripts in both cases). A message
must encode to at most 4096 bytes (a frame, header included) and may hold
what the v1 codec allows (chapter 20.4 of the book): no pointers, maps or
closures, and a Ref cannot be sent back into the domain that made it. A
message that cannot be encoded, or is too large, ends the **sender** with
`BadMsg` (9).

`sys.Config` keys provided by the host: `peer.id`, `peer.boot`, `domain.id`,
`domain.boot` and `server.clock_us` (monotonic microseconds, a measurement
aid). Settings cannot shadow them.

### `gogo/peer`

| Function | Purpose | Errors |
|---|---|---|
| `Door(peerID string, domain, timeoutMs int) (actor.PID, error)` | the door (main Actor) of a domain; this process's own PeerID reaches local domains | `BadArg`, `NoConnection` (no route by the deadline), `Timeout` |
| `Register(name, pid)` / `Unregister(name)` | public service names (1..128 bytes, 256 per VM) for live Actors of this domain | `Exists`, `TooMany`, `BadArg` |
| `Whereis(peerID, domain uint32, name, timeoutMs)` / `WhereisName(peerName, ...)` | look a public name up | `NotFound`, `Exists` (ambiguous peer name), `NoConnection`, `Timeout`, `BadArg` |
| `SetReady(bool)` | advisory application readiness of this domain | `Closed` once its drain began |
| `Resolve(name, domain, timeoutMs)`, `ResolveReady(...)`, `WaitReady(peerID, domain, timeoutMs)` | door by peer name; wait for Ready | `Exists`, `NoConnection`, `Busy` (reachable but not Ready, or draining) |
| `Status(peerID, domain)`, `Domains(cursor, limit)`, `Peers(cursor, limit)` | live observations; pages of 1..64, `next=-1` at the end; not atomic | `NoConnection` (no live route), `BadArg` |
| `Diagnostics(cursor, limit)` | candidate/member/pending/conflict/decision entries | `BadArg` |
| `Subscribe() (actor.PID, error)`, `Unsubscribe(sub)` | future `DomainUp`/`DomainDown`/`DomainChanged` events from a 512-record journal; a lagging subscriber gets `EventsLost` with `Overflow` and stops | the observer's startup error |
| `WatchDrain(stage) (actor.PID, error)`, `DrainDone(watch)`, `Draining()` | take part in the application drain (stages 0..3) | `Closed` (already draining), `Busy` (`DrainDone` before the notification) |
| `StartFactory`, `ChooseFactory`, `Create`, `InspectFactory`, `LocalLoad` | Actor placement across domains (key, load, affinity) | `Create`: `Closed` (target draining, `Uncertain=false`), `Busy` (capacity/Ready), `Timeout`/`NoConnection` with `Creation.Uncertain=true` |

Full contracts: [services and names](../runtime/server/PEER_SERVER.md#public-actor-services),
[status and readiness](../runtime/server/PEER_SERVER.md#domain-names-and-application-readiness),
[events](../runtime/server/PEER_SERVER.md#domain-event-subscriptions),
[factories](plans/2026-11-29-peer-factory.md),
[drain](../runtime/server/PEER_SERVER.md#application-lifecycle),
[diagnostics](../runtime/server/PEER_SERVER.md#identity-and-candidate-diagnostics).

### `gogo/node` in wide images

`node.Register`, `Unregister`, `Whereis("name/domain" or "PeerID/domain",
...)`, `Self`, `Nodes` and `Subscribe` map onto `gogo/peer`. A target must
name its domain. `node.Listen`, `ListenOpt`, `Connect` and `ConnectOpt`
return `Unsupported` (the host owns the transport); `node.Disconnect` is
v1-only and rejected. Events use stable `PeerID/domain` labels, and `node.EventsLost`
reports a gap.

### `gogo/resolve`

`resolve.Lookup(name, timeoutMs)` / `LookupAll` return IPv4 addresses (at
most 8) from the host resolver, run on the blocking pool. Errors:
`NotFound`, `Timeout`, `Busy` (pool or domain share full), `NoMemory`
(process budget), `BadArg`, `IO`. Also available on `gogo-server --star`; boards
answer `Unsupported`.

### `gogo/fs`

`--fs ID:/flash=DIR[,quota=BYTES][,ro]` (and `/sd`) gives a domain host
directories; calls run on the blocking pool, so only the calling Actor
waits. `--limit fs-open` / `fs-timeout-ms`, the `server fs` metrics line
and the rules: [book 9.8](book/09-storage.md#98-storage-on-a-server) and
[runtime/server/README.md](../runtime/server/README.md#gogofs-on-server-domains-implemented).

## What programs see: errors and outcomes

| Situation | Send | Call | Monitor / Link |
|---|---|---|---|
| target alive, reply in time | delivered | reply | normal Down/Exit with the target's reason |
| no reply within the timeout | (n/a) | `errors.Timeout`; a late Reply is dropped and counted (`late_replies`), the session stays up | (n/a) |
| target Actor already dead, its domain alive | dropped | `errors.NoConnection` | Down/Exit reason `NoProc` (4) |
| peer unreachable, session ended or fenced, target domain stopped or restarted, an old PID after a restart | dropped (at most once) | `errors.NoConnection` | Down/Exit reason `NoConnection` (11), exactly once |
| a queue is full (more than `channel-items` frames to one domain, `bridge.tx` full, process budget) | the whole session (or local domain pair) is fenced: all of the above as `NoConnection`; counted in `fenced_full`, `budget_rejected` | | |
| message too large or not encodable | sender exits `BadMsg` (9) | sender exits `BadMsg` | |
| remote Actor exceeds its memory | | | Down/Exit `OutOfMemory` (2); the session stays up |
| identity namespace exhausted (Ref64 serial, ActorID incarnations), or a full actor table in a wide domain on Spawn | | | the Actor exits `SystemLimit` (13) |
| this domain is draining | | requests still arrive; the application answers (for example `errors.Closed`) | |

Unknown outcomes: a Call that ended in `Timeout` or `NoConnection`, and a
`Create` with `Uncertain == true`, may or may not have executed. Use
idempotency keys and reconcile before retrying; see
[unknown results](../runtime/server/PEER_SERVER.md#unknown-results-idempotency-and-reconciliation).

Host-side codes (C API, startup errors, diagnostics): `PEER_PROFILE`
(compact and wide peers), `PEER_CAPABILITY` (an older binary or a missing
capability), `PEER_FULL` (a refused TLS/discovery admission or full table),
`SERVER_INVALID` (bad configuration, a compact image). The CLI prints the
offending field or `--limit` key.

## Command line

```text
gogo-server --peer-config FILE --domain ID:IMAGE.ggb [--domain ...] [options]
gogo-server init-id /absolute/state-directory   # print or create the PeerID
gogo-server limits [--limit KEY=VALUE]...       # print the effective limits
```

`gogo-server -h` groups the flags by task (Start, Cluster, Resources,
Placement, Operations); `--help-all` adds the maintainer flags (`--budget`,
`--rebuild-on-usr1`, `--workers`). Flags are written `-name` or `--name`.
`--star` instead of `--peer-config` is the v1 star (book chapter 24.10);
the two exclude each other.

| Option | Default | Range / meaning |
|---|---|---|
| `--peer-config FILE` | required | [peer configuration file](#peer-configuration-file) |
| `--domain ID:IMAGE` | required, 1..32 | uint32 IDs, unique; each image runs its own `main`; images at most 16 MiB, 64 MiB in total |
| `--config ID:FILE`, `--set ID:KEY=VALUE` | | per-domain `sys.Config` settings, at most 128 per domain |
| `--memory-mb N` | 64 | VM memory per domain, 1..1048576 MiB |
| `--max-actors N` | 16384 | live Actors per domain, 1..64512 (actor and port PIDs share 65536 slots; 1024 ports) |
| `--cpu-limit ID:PCT` | 100 | CPU time budget of one domain, 1..100% of a core |
| `--cpu ID:CPU`, `--numa ID:NODE` | OS placement | Linux thread affinity |
| `--io-threads K` | 1 | I/O threads, 1..16; a connection stays on the thread it started on (accepted ones are spread over the threads, a dialed peer goes to the thread of its slot) |
| `--io-cpu LIST` | OS placement | Linux affinity of the I/O threads, a CPU list such as `2-3,18-19` for all of them, or one list per thread: `0=2-3;1=10-11` (a thread not listed is not pinned); every CPU must be one the process may use, and other systems refuse the flag |
| `--blocking-threads N` | 4 | 1..64 |
| `--blocking-queue N` | 256 | 1..65536 waiting tasks |
| `--blocking-bytes N` | 1048576 | task memory, at least one resolve task |
| `--limit KEY=VALUE` | | repeatable; [host buffer limits](#host-buffer-limits---limit) |
| `--stats-ms N` | off | report [metrics](#metrics---stats-ms) every N ms, 1..60000 |
| `--peer-diag MODE` | `conflicts` | with `--stats-ms`: `all` also prints every diagnostic entry |
| `--budget N` | 32 | maintainer: scheduler passes per control check, 1..4096 |
| `--workers N` | number of domains | maintainer: optional assertion; must equal the domain count |
| `--rebuild-on-usr1 ID` | off | `SIGUSR1` rebuilds domain ID |

Exit status: 0 after a clean stop; 1 when a domain failed, a rebuild
failed, setup failed, or for invalid arguments or configuration (a usage
mistake is one line and `Run 'gogo-server -h' for usage.`).

## Peer configuration file

`key=value` lines, `#` comments; at most 64 KiB and 2047 bytes per line.
The file must be a regular file owned by root or the running user and not
writable by group or others. Numeric IPv4 addresses only.

| Key | Default | Range / meaning |
|---|---|---|
| `cluster` | required | 32 hex digits, nonzero |
| `state-dir` | required | absolute path, mode 0700, holds `peer.id` and `peer.lock` |
| `listen` | required | `a.b.c.d:port`; `0.0.0.0` allowed |
| `advertise` | required | address peers dial |
| `security` | required | `experimental-hmac` or `mutual-tls` (not in a `PEER_TLS=0` build) |
| `psk-file` | HMAC only | 64 hex digits + newline, mode 0600 |
| `tls-cert-file`, `tls-key-file`, `tls-ca-file` | mTLS only | [certificate rules](../runtime/server/PEER_SERVER.md#mutual-tls) |
| `peer` | none | `PEERID@a.b.c.d:port`, repeatable, at most 256 (and `max-peers`) |
| `max-pending` | 64 | 1..256 unauthenticated connections at once |
| `handshake-ms`, `connect-ms` | 5000 | 1..60000 |
| `heartbeat-ms` / `heartbeat-timeout-ms` | 1000 / 5000 | `heartbeat-ms < heartbeat-timeout-ms <= 60000`; both 0 turns heartbeats off |
| `drain-ms` | 1000 | 1..60000, transport drain at stop |
| `app-drain-ms` | 5000 | 1..600000, application drain and rebuild Ready wait |
| `peer-name` | none | at most 31 characters `[A-Za-z0-9][A-Za-z0-9_.-]*` |
| `discovery` | `static` | `static`, `join`, `bootstrap` (mTLS only) |
| `seed` | none | `[PEERID@]a.b.c.d:port`, at most 16; `join` needs one |
| `allow-peer-cidr` | none | IPv4 CIDR, at most 16; required with discovery |
| `max-peers` | 64 | discovery only, 1..256 |
| `max-discovery` | min(4, `max-pending`) | 1..min(32, `max-pending`) |
| `discovery-ms` | 5000 | 1..60000 |
| `member-ttl-ms` | 60000 | `discovery-ms`..600000 |

## Host buffer limits (`--limit`)

Every host buffer that carries traffic is charged to a node of one budget
tree before it is allocated. Byte values take `k`, `m`, `g` suffixes
(binary); counts at most 2^20, bytes at most 1 TiB. Defaults:

| Key | Default | Rule |
|---|---|---|
| `process-bytes` | `unlimited` | cap of all nodes below; must hold one frame outside its control reserve |
| `process-control-bytes` | `auto` (1/8 of `process-bytes`) | only with a finite `process-bytes`; with mTLS it must hold one `tls-connection-bytes` session plus two frames |
| `total-bytes` | 0 (unchecked) | at least `process-bytes` + every domain's `--memory-mb` |
| `domain-rx-items` / `domain-rx-bytes` | 256 / 2 MiB | each domain's receive inbox, incl. buffers reserved for granted credit |
| `bridge-tx-items` / `bridge-tx-bytes` | 256 / 2 MiB | the queue from domains to the I/O thread (per I/O thread, see below) |
| `channel-items` / `channel-bytes` | 64 / 256 KiB | per channel (source domain instance to destination domain instance); at most the queue limits |
| `net-rx-items` / `net-rx-bytes` | 4096 / 16 MiB | framed bytes read from sockets; 1/8 reserved for control |
| `net-tx-items` / `net-tx-bytes` | 8192 / 32 MiB | socket write queues; 1/8 reserved for control |
| `connection-tx-bytes` | 262232 (256 KiB + header) | per connection; at most `net-tx-bytes` |
| `tls-connection-bytes` | 64 KiB | charged per TLS session (an estimate of OpenSSL's buffers) |
| `max-calls` / `max-watches` | 1024 / 4096 | per-domain pending Call and Monitor/Link tables (VM memory, at most half of `--memory-mb`) |

A frame reserves about 4.2 KiB whatever its payload, so `bridge-tx-items`
bounds concurrent remote sends: 16 domains each with 16 Calls waiting for
credit fill the default 256 items exactly. With `--io-threads K` above 1,
`bridge-tx-*`, `net-rx-*`, `net-tx-*` and the TLS sessions are limits *per
I/O thread*: each thread's queue gets the full value, and a parent node
keeps the configured total for all of them together (`bridge.tx.0`,
`net.rx.0`, ... under `bridge.tx`, `net.rx`, ...). `connection-tx-bytes` is
per connection and `max-pending` per process, as before. Details:
[resource budgets](../runtime/server/PEER_SERVER.md#resource-budgets).

## Metrics (`--stats-ms`)

Every N ms the process prints one block on stderr. A domain line is also
printed once when a domain ends.

| Line | Fields |
|---|---|
| `server domain=` | `boot`, `state` (`new`, `starting`, `runnable`, `idle`, `throttled`, `done`, `stopped`, `failed`), `error`, `placement_errno`, `steps` (step calls), `cpu_ns`, `probe_ack` (the worker answered a control probe), `mem_peak` (VM bytes), `lifecycle` (`running`, `draining`, `flushing`, `quiesced`, `stopped`), `drain_timeout`, `drain_pending` |
| `server io_probe_ack=` | the I/O threads answered (the smallest acknowledgment of all of them); `active` (open sockets, including pending and discovery), `rx_frames`, `tx_bytes`, `tx_held_bytes`, `tx_connection_peak`, `tx_refused_connection`, `tx_refused_shared`, summed over the I/O threads |
| `server ioN` | one per I/O thread N: `connections`, `rx_frames`, `tx_frames`, `rx_bytes`, `tx_bytes`, `busy_ms` (the thread's CPU time, Linux), `probe_ack` |
| `server blocking` | `threads`, `busy`, `queued`, `completed`, `held_bytes`, `peak_bytes`, `submitted`, `refused_queue`, `refused_bytes`, `refused_domain`, `expired`, `canceled`, `late_dropped` |
| `server discovery=` | `static`, `joining`, `joined` or `bootstrap`; `peers` (authenticated business peers), `members`, `syncs`, `served`, `failed`, `rejected`, `anti_entropy`, `delta_tx`, `delta_rx`, `delta_dropped` |
| `server leave_received=` | `leave_tombstones`, `leave_unrecorded` |
| `server diag` | one line per conflict (all entries with `--peer-diag all`), 24 `key=value` fields ([format](../runtime/server/PEER_SERVER.md#identity-and-candidate-diagnostics)) |
| `server diag_summary` | `candidates`, `pending`, `conflicts`, `dial_attempts`, `dial_deferred`, `dial_refused`, `accept_refused`, `pending_timeouts`, `identity_conflicts`, `concurrent`, `unverified`, `replaced`, `conflicts_dropped`, `authenticated`, `disconnected` |
| `server local_channels=` | same-process traffic: `local_frames`, `local_bytes`, `local_rejected` |
| `server queue_frames=` | `queue_bytes`, `queue_channels`, `channel_rejected`, `queue_rejected`, `budget_rejected`, `fenced_full`, `fenced_nomem`, `credit_requests`, `credit_grants`, `credit_received`, `credit_waiting`, `credit_buffers`, `late_replies` |
| `server budget node=` | one per node: `parent`, `used`, `peak`, `limit`, `control`, `items`, `peak_items`, `item_limit`, `refused_data`, `refused_control` |
| `server budget_refusal` | the most recent refusal: `node`, `class`, `bytes`, `refusals` |

Event lines: `server rebuild domain= old_boot= boot=`, `server rebuild_ready
domain= boot=`, `server rebuild_failed domain= boot= reason=`
(`not-ready`, `ended`, `restart`). The final line at exit: `server
drain_done= drain_timeout= unflushed_frames= unflushed_wire_bytes=
leave_sent= leave_received= leave_tombstones= leave_unrecorded= app_drain=
app_drain_timeout= app_drain_pending=`. Program output is prefixed with
`[domain ID/BOOT] `.

Signs of trouble: a growing `fenced_full` or `budget_rejected` (senders
outrun a peer or a budget), `late_replies` growing with few local timeouts
(a peer answering old serials), `credit_waiting` that stays high (a slow
receiver), `delta_dropped` (membership broadcasts refused), `drain_timeout=1`.
The C API exposes the same data (`server_runtime_*_stats`,
`server_runtime_budget_next`, `server_runtime_peer_diag_next`), including
network counters the CLI does not print (`profile_rejected`, heartbeat
RTT and timeouts).

## Lifecycle, signals and rebuild

| Trigger | Effect |
|---|---|
| `SIGINT` / `SIGTERM` | application drain (up to `app-drain-ms`; skipped when no participant joined), then admission closes, VMs stop, the transport drains (`drain-ms`) and sends LEAVE; repeated signals do not extend deadlines |
| `SIGHUP` | rolling rebuild of running domains, one at a time: drain, restart with a new DomainBoot, wait up to `app-drain-ms` for `SetReady(true)` before the next; failure stops the rebuild and makes the exit status 1 |
| `SIGUSR1` with `--rebuild-on-usr1 ID` | the same rebuild for domain ID only |
| C API | `server_domain_drain` + `server_runtime_restart`, `server_runtime_stop` |

A rebuilt domain is a new instance: old PIDs fail with `NoConnection`;
names, services, factories, subscriptions and Ready start empty; nothing is
replayed. At a drain deadline the VM is torn down without running Actor
code (trapped exits do not delay it); only a native host callback that
never returns can. State machine and guarantees:
[application lifecycle](../runtime/server/PEER_SERVER.md#application-lifecycle).

## Capacity and memory costs

Per process:

| Item | Limit | Cost |
|---|---|---|
| domains | 1..32 per process; 32 domain IDs per remote session | one thread and one VM each |
| remote peers | 256 (`peer` lines or `max-peers`) | one socket; one candidate/diagnostic slot |
| pending handshakes / discovery exchanges | `max-pending` (≤ 256) / `max-discovery` (≤ 32) | one socket each, for at most `handshake-ms` |
| threads | domains + 1 I/O + blocking threads + the controller | |
| event journal | 512 records per process | fixed |
| diagnostics | fixed tables | 208 B per entry, double-buffered: about 230 KiB with discovery defaults, 0.86 MiB at the maxima |

Per domain (VM memory, under `--memory-mb`):

| Item | Limit | Cost |
|---|---|---|
| live Actors | `--max-actors`, 16384 (≤ 64512) | 8 B actor-table slot + 16 B wide incarnation/export slot per configured slot (preallocated), plus 144 B per live idle Actor (measured; more with a larger stack, heap or mailbox) |
| ports | 1024 | |
| pending remote Calls | `max-calls`, 1024 | 56 B + reply header |
| remote Monitors/Links | `max-watches`, 4096 | 72 B + notice |
| route slots | per peer/domain pair | 152 B each |
| public service names | 256 | 36 KiB table on first registration |
| remote Actors and origins seen | no table | 0 B outside live values: a wide PID/Ref value is 56 B + 4 B while it is live; a queued message carrying one remote PID 72 B |
| dispatcher | | 960 B |

Identity counters do not wrap: an Actor slot's 48-bit incarnation, Ref64
serials, Link edge serials and route tokens retire at their maximum (new
work then fails with `SystemLimit` or `PEER_FULL`), and a stale ID is
answered as gone. The compact proxy (3072), origin (65535, never freed) and
export tables of the experimental compact profile are not used by
`gogo-server`. Measured with `make test-peer-churn`: 2,048,000 remote Actor
lifecycles, 32,000 reconnects and 8,000 domain restarts with memory
identical (0 B deviation) at every checkpoint;
see [identity capacity and churn](../runtime/dist/peer/README.md#identity-capacity-and-churn).

Per channel (source and destination domain instances; local pairs included):
`channel-items` frames (64) and `channel-bytes` (256 KiB) of host queue,
at most 16 outstanding wire credit units (frames) to a remote domain, and
round-robin service by frame. Each inbox preallocates 256 channel slots
(16 KiB) and 256 flow descriptors (48 KiB per domain RX, 20 KiB for the
process TX); a 32-domain process holds about 528 KiB of channel slots and
1.5 MiB of flow descriptors (64-bit Linux sizes).

Host buffers: the [budget tree](#host-buffer-limits---limit). Peak RSS in
the benchmarks stayed at 4-41 MiB per process; the soak pilot's long-lived
process stayed at 14-17 MiB.

**Measured Actor capacity** (box-1, 2026-11-30;
[record](plans/2026-11-30-peer-box1.md#4-actor-capacity),
`tools/peer-capacity.sh`): an idle Actor (blocked in `Receive`) costs
**168 B of VM memory** (144 B for the Actor plus the 24 B table slot that
`--max-actors` preallocates) and **172 B of RSS**, 184 B all-in with the
process and domain baselines. A domain's VM with an empty table is
0.36 MiB; a 32-domain process with no Actors is 23 MiB RSS (0.73 MiB per
domain), 73 MiB with `--max-actors 64512`. One host held **784 million idle
Actors** in 380 processes x 32 domains x 64,510 Actors at 134.5 GiB RSS
(stopped there by choice, no swap), started in 45 s (about 17M Actors/s
across the host; one domain spawns about 1.1M/s) and stopped in 2.7 s.
Actors use no threads, file descriptors or mappings: threads, fds and maps
grow only with domains and processes (38 threads, 141 fds and about 180
maps per 32-domain process). Per process the bound is 32 domains x 64,512
slots = 2.06M Actors; per host it is memory.

## Kernel socket buffers

Kernel memory is **not** in the budget tree. What a peer connection can
hold in the kernel was measured on both test hosts (2026-11-30;
[record](plans/2026-11-30-peer-capacity-docs.md)).

Operating system defaults on the test hosts:

| | Linux 6.17 (Ubuntu 24.04) | macOS 15.7 |
|---|---|---|
| initial send / receive buffer | `tcp_wmem` 16 KiB, `tcp_rmem` 128 KiB | `sendspace` / `recvspace` 128 KiB |
| autotuning maximum | send 4 MiB, receive 32 MiB (`tcp_wmem`/`tcp_rmem` max; 6 MiB on older kernels) | 4 MiB / 4 MiB (`autosndbufmax`/`autorcvbufmax`) |
| explicit `SO_RCVBUF`/`SO_SNDBUF` cap | 208 KiB (`rmem_max`/`wmem_max`, doubled by the kernel) | 8 MiB (`kern.ipc.maxsockbuf`) |
| global cap | `tcp_mem` 5.8 / 7.7 / 11.5 GiB (pressure thresholds on a 123 GiB host) | mbuf pool |

A plain TCP stream whose reader stops reading pins, in sender queue plus
receiver queue: 1.8 MB (macOS loopback, cold) to 8.4 MB (after 256 MiB of
traffic); 2.7-4.7 MB on Linux loopback; and over the Wi-Fi LAN 18 MB from
the Mac to Linux (Linux autotuned its receive buffer to 20 MB) and 8.3 MB the
other way. 256 such connections would be gigabytes, bounded only by the
global caps.

`gogo-server` traffic does not reach those sizes, because Actor data travels
only under wire credit: a sender transmits a data frame only after the
receiver has reserved a whole frame buffer for it in the destination
domain's RX inbox. So the Actor data a connection holds in kernel buffers is
at most its outstanding credit (16 frames of at most 4 KiB per channel),
and all inbound Actor data in a receiving process is bounded by its
domains' RX reservations (`domain-rx-items` x about 4.2 KiB: about 1 MiB per
domain by default), whatever the number of peers. Measured with the
receiving process stopped (`SIGSTOP`) while 8 sending domains streamed
3.9 KB messages to 8 receiving domains (64 channels): 1.2 MB per connection
on both macOS and Linux (about 0.1 MB with 16 channels).

Not bounded by credit:

- control frames (heartbeats, credit, status, membership): small and paced;
- unauthenticated connections: up to the initial receive buffer each
  (measured about 0.1 MB on Linux, up to 0.43 MB on macOS) for at most
  `handshake-ms`, so up to `max-pending` times that;
- a trusted, authenticated peer that violates credit is fenced when its
  data is read; while reads are paused, the kernel may hold up to the
  autotuned receive buffer;
- a peer that stops reading holds our already-credited data until
  `heartbeat-timeout-ms` ends the session.

The runtime therefore leaves `SO_SNDBUF`/`SO_RCVBUF` to the operating
system. Fixing them would disable Linux receive autotuning, and an
unprivileged process cannot ask for more than `rmem_max` (208 KiB by
default; the kernel doubles it for overhead), which leaves roughly 200 KiB
of window per connection: about 35 MB/s at 6 ms RTT and 4 MB/s at 50 ms,
while the credit bound stays the same. To cap kernel memory, use the system settings, which apply to
every socket (`net.ipv4.tcp_rmem`, `tcp_wmem`, `tcp_mem` on Linux;
`net.inet.tcp.autorcvbufmax`, `autosndbufmax`, `kern.ipc.maxsockbuf` on
macOS). Plan host memory as process budget + every domain's `--memory-mb` +
kernel buffers (about the inbound RX reservations plus outstanding outbound
credit, plus pending handshakes).

## Upgrade and migration

- **No rolling upgrade across the wide-profile change.** A `gogo-server` that
  offers and requires the wide identity profile (capability 2048) and one
  built before it never form a session (`PEER_PROFILE` on the new side,
  `PEER_CAPABILITY` on the old). Stop and upgrade every host of a cluster
  together. The same applies to earlier required capabilities (DOMAIN_STATUS
  512, DIRECTORY 1024, LEAVE 256, CREDIT): there is no mixed-version mode.
- **Images.** Peer mode runs only `wide_identity` images (`gogo build`
  for target host, image format 15.9) and refuses a compact one at
  startup with `domain N image does not require wide_identity`. Rebuild
  programs; a program that used `node.Listen`/`Connect` must let the host
  own the transport and address domains as `name/domain`.
- **v1 is unchanged.** Compact images, `gogo-sim`, `gogo-server --star`, boards and the
  v1 star protocol keep their formats; a v1 node of the release before the
  peer runtime interoperates with the current one
  ([compatibility record](plans/2026-11-30-peer-compat.md)). v1 and peer
  processes do not talk to each other.
- **Identity.** Keep `peer.id` (the state directory) across upgrades and
  restarts; never copy it to another live host. Every restart is a new
  PeerBoot: re-resolve doors and services after it.
- **Credentials.** mTLS files are read at start; rotate by restarting.

## Tested environment

| Host | Hardware | OS, poller | Toolchain |
|---|---|---|---|
| Mac Studio | Apple M3 Ultra, 32 cores | macOS 15.7.9, kqueue | Apple clang 17, OpenSSL 3.6, Go 1.27.1 |
| Workstation | AMD Ryzen 9 9950X, 32 threads | Ubuntu 24.04.3, Linux 6.17, epoll | gcc 13.3, clang 18, OpenSSL 3.0.13, Go 1.27.1 |
| box-1 | HP DL380 Gen9, 2 x Xeon E5-2650 v4 (Broadwell, 24 cores / 48 threads, 2 NUMA nodes), 188 GiB | Debian 13.8, Linux 6.12, glibc 2.41, epoll | gcc 14.2, clang 19.1, OpenSSL 3.5.9, Go 1.27.1 |

The Mac and the workstation were shared with other work during every run
and are on Wi-Fi; box-1 is dedicated (quiet) and wired.

| Evidence | Where | Result |
|---|---|---|
| `make test` and the CI list of peer/server targets, normal, ASan/UBSan (LSan on Linux) and Clang TSan | Mac, workstation | pass |
| `make test`, `test-peer-worker`, `test-peer-server[-tls]`, their ASan/UBSan/LSan and Clang TSan variants | box-1 | pass (after a test-only GCC 14 fix) |
| two physical hosts on one Wi-Fi LAN (RTT 4.5-10.6 ms): 25 scenarios (mesh with kill/restart, identical local/remote semantics, traffic, domain rebuild, discovery), HMAC and mTLS, 3 runs | Mac + workstation | 75/75 |
| three physical hosts, one process per host, every rotation: 28 scenarios (A–C direct traffic while B is killed/stopped on each host, discovery with the seed on each host, isolated domain rebuild, identical semantics, traffic with budgets back to zero), HMAC and mTLS, 3 runs ([record](plans/2026-11-30-peer-box1.md#2-three-physical-hosts)) | Mac + workstation + box-1 | 84/84 |
| network namespace fault injection: 18 scenarios (partitions, delay/loss, late replies, reconnect storms, wrong credentials, half-open handshakes, slow consumer, kill -9, remote OOM, shutdown races), 3 runs; ASan/UBSan/LSan subset | workstation | 54/54; 24/24 |
| identity churn (`GOGO_PEER_CHURN_SCALE=1000`) | macOS | 0 B memory deviation |
| soak pilots with `tools/peersoak` (5 processes x 3 domains, mTLS discovery, faults every 8-40 s): 90 min; 30 min ASan; 25 min ASan stress; 20 min with 8 processes x 4 domains | workstation | 0 violations; no RSS trend |
| bridge word protocol (scaling phase 2): every interleaving of a model with 2 writers and 2 readers, each rule also broken; white-box ordering tests; 16 domains sending while connections and local pairs are fenced, cleaned and reused, plain and Clang TSan ([record](plans/2026-12-02-server-scaling.md#phase-2-the-bridge-split)) | Mac, workstation | pass |
| I/O shards (scaling phase 3): the network suites with 2, 4 and 16 shards per node (placement, a reconnect moving between shards, a passed socket dropped unread, rivals on another shard), the runtime and process suites with 3 I/O threads, the bridge stress test with 2 control shards, three more word models, plain and Clang TSan; a 2-hour `tools/peersoak` run with `--io-threads 4` ([record](plans/2026-12-02-server-scaling.md#phase-3-io-shards)) | Mac, workstation | pass (0 violations, 149 faults, RSS at most 18.6 MiB) |
| 24-hour soak with `tools/peersoak` (5 processes x 3 domains, mTLS discovery, faults every 8-40 s), code 7a3ce899 ([record](plans/2026-11-30-peer-soak.md#results)) | box-1 | 0 violations in 24 h: 1769 faults, 269M Calls, no sink gap or duplicate; never-killed node flat after warm-up (52 KiB/h) |
| v1 compatibility, MCU builds and image sizes | both hosts, ESP-IDF 6.1 builds (not flashed) | pass; VM core +360 B |
| performance matrix (1-16 domains, 3 s windows) | Mac, workstation, LAN | [measured, not guaranteed](plans/2026-11-30-peer-performance.md) |
| quiet performance matrix, 24/48 domains, NUMA placement | box-1 | [measured](plans/2026-11-30-peer-box1.md#3-quiet-performance-matrix-on-box-1); see [performance](#performance-on-the-test-hosts) |
| idle-Actor capacity up to 784M Actors (380 processes x 32 domains) | box-1 | [measured](#capacity-and-memory-costs): 168 B VM / 172 B RSS per Actor |

Not tested: four or more physical hosts, a link without Wi-Fi between two
hosts (every pair crossed at least one Wi-Fi hop), WAN links (beyond netem
40 ms), IPv6/NAT, more than 8 communicating processes or 16 domains per
process under message load, 256 peers, CPU throttling under faults, TSan
under namespace faults, discovery seed loss under partition, hardware
failure.

### Performance on the test hosts

Short closed-loop runs, 64-byte Calls (W = domains per process); details
and every case in the [performance record](plans/2026-11-30-peer-performance.md),
the [box-1 record](plans/2026-11-30-peer-box1.md#3-quiet-performance-matrix-on-box-1)
and, for the rows marked *, the [scaling record](plans/2026-12-02-server-scaling.md)
(phases 1 to 3; Ryzen only; the Xeon numbers of those rows predate it).

| | Ryzen 9 9950X (shared) | Xeon E5-2650 v4 x2 (quiet) |
|---|--:|--:|
| independent CPU loops, W=1 / 16 | 33.2M / 416M (12.5x) | 10.0M / 137M (13.7x); 24: 20.3x; 48 threads: 23.4x |
| same-VM Calls, 4 per domain, W=1 / 16 | 470k / 6.08M | 88.7k / 1.21M |
| cross-domain Calls*, 16 per client domain, 1 / 2 / 4 / 8 / 16 domain pairs | 299k / 584k / 1.08M / 1.92M / 2.43M | 31k (2 pairs) |
| loopback mTLS*, W=4, 16 per client domain | 71k across CCDs, 79k with `--io-cpu` on the clients' CCD (phase 1) | 10.7k (W=1) |
| loopback HMAC*, W=4, 16 per client domain | 78k across CCDs, 96k with `--io-cpu` (phase 1) | |
| loopback mTLS*, one Call in flight | 14.7k (p50 67 us) | 1.26k (HMAC, p50 799 us) |
| fan-in mTLS*, one server, 16 client processes, `--io-threads` 1 / 2 / 4 | 62.8k / 125.8k / 285.5k | |

With 63 configured but unreachable peers (about the route table of
discovery's default `max-peers` 64), local and loopback Calls stay within
10% of their rate without them (before phase 1: 8-11x slower locally,
1.5-3.7x on loopback).

The Xeon same-VM row ran a tree whose benchmark clock read was about 3.5x
dearer (fixed since; see the
[scaling record](plans/2026-12-02-server-scaling-measurements.md#same-vm-regression-cause-and-fix)),
so it understates same-VM Calls there; it was not re-measured.

Messaging on the Broadwell server is 5-11x slower than on the desktop CPU,
more than its 3-5x slower compute, because the paths are syscall- and
wakeup-bound and a syscall costs 489 ns there against 41 ns (Meltdown/MDS
mitigations). On a two-socket host, independent domains need no pinning
(OS placement within 2% of one domain per core), but domains that exchange
messages lose 13-40% when they sit on different sockets: give them one
node with `--numa`.

## Known limits

- **Channel fence at 64 frames.** More than `channel-items` (64) frames, or
  256 KiB, queued to one remote domain faster than credit returns fences
  the whole session. Pace streams (a Call every few dozen Sends).
- **`bridge.tx` 256 items.** At 16 domains x 16 concurrent remote Calls the
  default TX queue is full (one queue per I/O thread: it is the sends to
  the peers of one thread that count); raise `bridge-tx-items` for more
  concurrent remote sends.
- **One connection, one I/O thread.** A peer's connection stays on the
  I/O thread it started on, which carries its sockets, HMAC/TLS, framing
  and credit: one peer's traffic does not grow with domains or
  `--io-threads` (loopback about 60-80k Calls/s on the Ryzen host; about a
  fifth less when the I/O thread and the peers' sockets sit on different
  CCDs: pinning it to the clients' CCD with `--io-cpu` gave +23-27% on
  loopback). Several peers do: one server with 16 client processes reached
  62.8k / 125.8k / 285.5k Calls/s with 1 / 2 / 4 I/O threads (scaling
  phase 3). `--io-threads` stays 1 by default.
- **I/O threads do not isolate peers.** With `--io-threads K` the threads
  still share the parent budgets (`bridge.tx`, `net.rx`, `net.tx`, `tls`)
  and the process budget: one peer's burst on one thread can use up a
  parent, and then sessions on the other threads are fenced when they
  cannot queue, exactly as with one thread. Each thread's own node gets
  the full configured limit, so there is no per-thread share to lower;
  per-connection limits (`connection-tx-bytes`, `channel-items`) are what
  bound one peer.
- **Cross-domain traffic scales with domain pairs** (6.4x the 1-pair rate
  at 8 pairs and 8.1x at 16 on the Ryzen host; no lock is shared per
  message since scaling phase 2). What limits it now is each destination
  domain's inbox mutex (7-9% of its acquisitions contended at 8-16 pairs)
  and the cores; independent domains scale as before (7.5x at 8 and 12.5x
  at 16 workers).
- **Credit round trips.** A Call on an idle channel costs three network
  round trips (credit request/grant, request, reply credit).
- **Reconnect backoff** doubles from 250 ms to a fixed 30 s cap (jittered),
  not configurable; only the lower PeerID dials.
- **IPv4 only**, numeric addresses, no DNS for peers or seeds, no NAT
  traversal; `gogo/resolve` returns IPv4 only.
- **No host UDP**, no DHCP; domains have TCP (`tcp`, `tcp_listen`),
  `resolve` and the peer transport.
- `experimental-hmac` authenticates but does not encrypt; discovery needs
  mTLS. No credential hot reload or CRL/OCSP.
- The application drain is cooperative and local; remote peers see only
  Ready withdrawn. Factories join only with `FactoryOptions.Drain`.
- Kernel socket buffers, OpenSSL's real allocations (estimated by
  `tls-connection-bytes`) and thread stacks are outside the budget tree; the
  default `process-bytes` is unlimited.
- At most 32 domains per process; `--max-actors` applies to every domain.
- More: [known issues](known-issues.md#distributed-actors-gogonode).
