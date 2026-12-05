# Server runtime primitives

The optional [TLS transport adapter](../../docs/plans/2026-11-29-peer-tls.md)
provides TLS 1.3, mutual certificates and PeerID/cluster SAN binding on the
I/O owner. It is connected to `gogo-server`'s peer mode; see
[TLS provisioning and configuration](PEER_SERVER.md#mutual-tls).
TLS discovery channels can learn an unknown seed's certified PeerID.
The server supports explicit join/bootstrap, bounded periodic seed snapshots
and dynamic direct Actor sessions; see [automatic discovery](PEER_SERVER.md#automatic-discovery).
Discovery is tested on Linux and macOS, across two hosts and in the soak
pilots; discovery under network faults is not.

The server runtime uses fixed VM ownership: only a VM's worker accesses its
Actors, allocator, mailbox, ports and codec. The code in this directory is
host-only and is not linked into MCU firmware. The implementation roadmap
is [peer-runtime-plan.md](../../docs/plans/2026-11-29-peer-runtime-plan.md).

`gogo-server --star` uses v1 networking. `gogo-server --peer-config` (peer mode)
runs wide identity images with fixed workers and the peer dispatcher;
see [PEER_SERVER.md](PEER_SERVER.md). A `wide_identity` image requires the
wide VM profile described in [the peer runtime](../dist/peer/README.md).

`peer.Subscribe` observes domain lifecycle, Ready and directory changes with
full instances and remote session generations. A fixed process journal
reports explicit gaps; the VM owner delivers events through a waiting port.
`server_runtime_peer_event_stats` exposes the sequence, capacity, allocated
journal bytes, active subscriptions, overrun reads and sequence exhaustion.
See the [event contract](../../docs/plans/2026-11-29-peer-events.md).

Blocking host work (host name resolution through the `resolve` port and
`gogo/resolve`) runs on a [bounded blocking pool](#bounded-blocking-pool-implemented)
with copied inputs/outputs and owner-checked completions.

Factories now support key/load/affinity placement across explicit domains.
The target executes local SpawnLink; no closure or VM pointer crosses threads.
`peer.LocalLoad` samples the owning VM's queue and allocator on demand.
See the [factory contract](../../docs/plans/2026-11-29-peer-factory.md).

## Peer host startup

`peer_config.h` and `peer_host.h` provide process-level inputs for the peer
controller. They have no VM dependency and are separate from the default
v1 server build. `peer_network.h` now consumes this snapshot for real
listening/static dialing, described below. `gogo-server` connects this controller
to VM workers through the bounded owner bridge.

The parser accepts at most 64 KiB, 2047 bytes per line, 256 static peers,
and 1023 bytes per path. It returns an immutable configuration snapshot;
no DNS, environment substitution, file writes or connection attempts occur
while parsing. Unknown keys, duplicate singleton keys, duplicate peer IDs
or addresses, self advertise addresses and malformed values fail. Errors
contain only a static field label, line number and optional system errno.
No key material or arbitrary configuration values appear in diagnostics.

Example configuration for `gogo-server --peer-config`:

```ini
cluster=632bb7d20404a9f65d915cb10fef3892
state-dir=/var/lib/gogo/peer-a
listen=0.0.0.0:4371
advertise=10.0.0.1:4371
security=experimental-hmac
psk-file=/var/lib/gogo/cluster.psk
peer=e60f94255c234e0a8121d503c6a47cda@10.0.0.2:4371
max-pending=64
handshake-ms=5000
connect-ms=5000
heartbeat-ms=1000
heartbeat-timeout-ms=5000
```

The first five fields are required, even without `peer` lines. HMAC mode
requires `psk-file`; mutual-tls requires the three TLS credential paths and
forbids a PSK. IDs are 32 hexadecimal digits and nonzero. Addresses are
numeric IPv4 with a port in 1..65535; wildcard is permitted only for listen.
DNS/IPv6 are not supported by this initial adapter. `max-pending` is 1..256;
connect and handshake timeouts are 1..60000 ms. Heartbeat defaults are
1000/5000 ms, with `1 <= heartbeat-ms < heartbeat-timeout-ms <= 60000`.
Programmatic zero/zero heartbeat fields select those defaults; a partial
zero configuration is invalid. These values are validated here and enforced
by the static network controller. Paths are absolute, without empty, dot or
dot-dot components. File loading rejects a symlink final component,
nonregular files, owners other than effective uid/root, and group/world
writable configuration files. Path ancestors must be trusted.

`server_peer_host_open` performs blocking startup I/O before threads start
(and after any fork). The state directory must already exist on a local
filesystem, owned by the effective uid with mode 0700. The host opens it
without following its final symlink, holds an exclusive nonblocking lock
on `peer.lock`, and keeps that descriptor until close. Concurrent attempts
using the same state return Busy. The lock file persists after shutdown;
its presence is not a live-process test. Do not delete/replace a running
host's state directory/lock, or clone the directory for another peer.
This is a local process ownership guard, not distributed identity consensus.
The descriptor uses CLOEXEC, and inherited descriptors retain the lock
until all copies close. See [flock ownership](https://man7.org/linux/man-pages/man2/flock.2.html).

On first HMAC open (or offline `init-id`), `peer.id` is created with a random nonzero 128-bit PeerID,
using the format `gogo-peer-id-v1\n` followed by 32 hex digits and newline.
The file is owner-only (0600). Creation writes a private exclusive temp file,
flushes it, publishes with `linkat` without overwriting an existing name,
unlinks the temporary name, and flushes the directory. Both file and
directory sync failures refuse startup. Existing malformed/unsafe identity
files are errors, never a reason to generate a replacement. A failure after
publication may leave a valid ID for the next attempt. A crash between
publication and temp removal may leave an extra hardlink; reopening retains
the same identity. See [linkat's no-overwrite rule](https://man7.org/linux/man-pages/man2/link.2.html)
and [directory durability](https://man7.org/linux/man-pages/man2/fsync.2.html).

Every successful host open generates a new PeerBoot, while each session
attempt gets a fresh 32-byte nonce through OS `getentropy`. Random failure
or an all-zero result refuses the operation with no clock/VM-PRNG fallback.
Nonce failure does not mutate the caller's session or lease. The kernel may
wait for its initial entropy pool during startup; there is no weak fallback.
See [getentropy](https://man7.org/linux/man-pages/man3/getentropy.3.html).

HMAC mode is explicit and experimental: it authenticates a shared trust
domain, does not encrypt, and lets key holders impersonate peer identities.
The PSK file must be an effective-uid-owned regular file with mode 0600,
one link, and exactly 64 hex digits plus newline encoding 32 random bytes.
All-zero keys, passwords, symlinks, FIFOs and extra/truncated bytes fail;
there is no built-in key. Read buffers and host secret storage are erased.
`server_peer_host_session_init` checks the static allowlist, derives the
canonical dialer role, and creates the existing HELLO/AUTH/READY state
machine. A valid host snapshot is not an authenticated connection.
`server_peer_host_session_tls` additionally requires a verified connection
from the host's exact credential context. The TLS controller authenticates
and checks the static allowlist before framing HELLO/READY, and never falls
back to HMAC/plaintext. TLS startup requires an existing persistent identity.

`make test-peer-host` runs eight configuration/identity groups and two
startup-fault groups: bounded parsing, bad inputs/files, persistent IDs,
concurrent first startup, real process crash/reopen and exec lock release, 64 fresh-nonce mutual
handshakes, entropy failure, partial writes and each injected publication
failure. `test-peer-host-san` and `test-peer-host-tsan` run the same cases.
Linux and macOS 15 (kqueue, Homebrew OpenSSL 3) have been exercised
locally; CI runs both.

## Static peer network controller (implemented library)

`peer_network.h` owns one listener, bounded connecting/accepted endpoints,
and one retained session lease per static PeerID. It uses the same reactor
engine as v1 through `server_reactor_new_owned`: the process I/O owner calls
`server_peer_network_step`, which handles listener/connect readiness,
framing, HMAC/sequence checks and session state on that one thread. It
creates no extra thread and has no VM dependency. The runtime must assign
it an I/O owner; it must not be driven on an Actor worker. The default
`gogo-server --star` entry still uses v1.

Startup binds the configured IPv4 listener or releases partial setup on
failure. The lower PeerID initiates each persistent connection; every
accepted HELLO must name an allowlisted peer in the expected direction
and cluster. HELLO is only a claim: `up` occurs after actual HMAC proof and
mutually submitted/verified READY. Unknown peers, wrong keys and duplicate
healthy sessions cannot replace the existing lease. Connect completes via
nonblocking readiness and `SO_ERROR`, with a configured deadline; an error
discards that socket. See [connect completion](https://man7.org/linux/man-pages/man2/connect.2.html).

There are at most `peer_count + max_pending` endpoint slots and at most
`max_pending` unready attempts. At most eight dials and sixteen accepts
start per pass, with rotating dial priority. The accepted socket deadline
includes the initial HELLO and incomplete length prefixes. Outbound connect
and handshake deadlines are separate. Failures use capped exponential
backoff (250 ms through 30 s caps), with half-to-full-cap phase jitter derived
from the random process boot and peer ID. This scheduling hash is separate
from security entropy. Resource errors temporarily disarm the listener;
pending connections do not grow an unbounded fd list. Nonblocking accept
and its error behavior follow the [socket contract](https://man7.org/linux/man-pages/man2/accept.2.html).

All APIs and callbacks are I/O-owner-only. `up`, `frame` and `down` callbacks
publish independent host buffers/control state, never access a VM or invoke
language codecs. Incoming payloads are immutable and borrowed only until
the callback returns. `send` accepts a complete authenticated-session frame
into the existing bounded TX queue, or fences that exact connection; it
does not ACK delivery or replay after reconnect. An optional borrowed
`command_fd` integrates the worker/control inbox into the same poller.
The caller drains and acknowledges that inbox; the network does not consume
its commands. The domain mux below checks frame routes and announced
instances; export permission and Actor decoding belong to the VM adapter.

A public token contains the configured peer index, nonwrapping lease
generation and SessionID. A failing announced session closes admission
before exactly one `down` callback. `down` must reliably signal every affected
consumer, including during OOM. The owner calls `cleaned(token)` only after
all worker queues/routes/pending/watches for that exact session are cleared.
The controller also waits for old raw inbox buffers and reactor-owned socket/
TX/RX state to retire. Only then is its lease reusable. New sockets may
authenticate while fenced, but cannot send READY. Late send/fail/cleanup
tokens return Stale and cannot act on a replacement. Immediate `stop` closes
all transports and delivers terminal callbacks without waiting for worker
ACKs; callback contexts must remain alive through network destruction.
For bounded graceful exit, the owner calls `quiesce` to stop accepts/dials/
discovery, drains accepted outgoing traffic, then calls `leave` to queue the
exact-owner LEAVE and seal further sends. Continue `step` until `drained`
(all active sessions closed/fenced and TX storage released), or an absolute
deadline, then `stop`. Keeping reads active lets the receiver process LEAVE
before closing. This is not a delivery or execution ACK. The worker bridge
implements this sequence with configurable `drain-ms`; see the
[shutdown contract](../../docs/plans/2026-11-29-peer-shutdown.md).

RX items/bytes, TX items/bytes and per-connection TX bytes are explicit
limits. The minimum RX budget can hold one maximum-size frame. Full RX
storage pauses socket reads; complete-frame release permits progress.
Current network failure scope is a whole peer connection. The worker bridge
provides host channel quotas, round-robin service and negotiated network credit.
Dynamic discovery is described in `PEER_SERVER.md`. The optional TLS backend
shares this controller and its connection/deadline/cleanup limits.

Transport heartbeat runs on that same I/O owner. Network defaults offer it
as an optional capability; the domain mux defaults require it in HELLO.
Legacy peers can still use the lower-level network library when it is not
required; `heartbeat_active` explicitly reports which active connections
have it. Application `send` cannot inject controller-owned PING/PONG.
Every peer has at most one outstanding probe, normally one second after
activation or the last matching PONG. Periodic probes also run during busy
application traffic, so incoming traffic cannot hide an outbound blackhole.
A missing PONG normally closes the session five seconds after submission;
the existing reliable down/consumer-cleanup gate controls reconnection.

An observed local owner stall grants at most one extra timeout per probe;
queued responses are processed before timeout decisions. Owner-lag events
and elapsed milliseconds, probe/PONG counts, stale PONGs, timeout counts,
active heartbeat sessions and maximum observed RTT are exposed in network
stats. RTT includes local queues and owner scheduling. Long local stalls or
TCP head-of-line blocking can still terminate a healthy remote session;
this bounded failure detector does not assert business consensus or VM
health. Per-domain scheduling probes remain separate. Control traffic still
shares bounded TX capacity; failure to accept it fences the session.

`make test-peer-heartbeat` runs five deterministic state groups and 34 real
TCP groups on epoll/poll, including bidirectional and asymmetric loss without
EOF, blocked writes, independent A-C survival when B fails, cleanup-gated
reconnect, finite local-stall tolerance, legacy capability negotiation,
authenticated malformed controls, stale PONGs and heartbeat submission OOM.
Tests drive `step(-1)` to verify deadlines without caller polling. Normal,
ASan/UBSan(/LSan) and Clang TSan pass on Linux (epoll) and macOS 15 (kqueue).

`make test-peer-network` covers 15 groups on epoll (Linux) or kqueue (macOS)
and poll. The original nine cover three
independent host instances and I/O-owner threads on real loopback TCP,
canonical full mesh, 7-byte writes/17-byte I/O budgets, wrong/duplicate
peers, old-cleanup gating, B host reconstruction with a new boot, stale
tokens, A-C survival, allocation failure, slow/incomplete handshakes,
pending caps, refused connects, wrong-key recovery and bind rollback. Both
dialer-side and acceptor-side cleanup gates are exercised; a new incoming
connection may authenticate while the acceptor's old workers remain unacked,
but it cannot publish a route or deliver application frames until cleanup.
These are authenticated transport records; compiled Actor coverage is in
`test-peer-worker`, `test-peer-server` and `test-peer-server-tls`.
The reconstruction test is in one test process, not a multi-process server
deployment test. Memory/thread targets are `test-peer-network-san` and
`test-peer-network-tsan`. Existing inbox/reactor, fixed-worker and v1
reactor distribution regressions also run after the shared-engine change.

## Peer domain routing (implemented I/O-owner library)

`peer_mux.h` wraps the static network controller with a bounded domain
catalog and exact route tokens. One peer connection carries every domain;
the mux creates no threads and never accesses a VM. `DOMAIN_MUX` is offered
and **required in the authenticated HELLO**, so an incompatible peer fails
before READY. Mux defaults also require HEARTBEAT. The network configuration
exposes `required`; its default remains `IDENTITY` for lower-level transport users.

After a local domain can receive, the owner calls `local_up(id, boot)`. All
current peers receive DOMAIN_UP, and each new connection receives the current
local catalog. Both DOMAIN_UP and DOMAIN_DOWN have a **12-byte payload**:
u32 DomainID then u64 DomainBoot, little endian. Their four header domain
fields are zero, as required by the v2 wire format. PeerID/PeerBoot come from
the authenticated connection, never from a claimed payload. Domain zero is
valid; boot zero is invalid. An exact repeated UP is idempotent. Replacing a
live instance without DOWN conflicts; a late DOWN cannot remove a different
boot. Boots are opaque and must not be reused during the owner's PeerBoot.

The three callbacks (`up/frame/down`) receive borrowed host data on the I/O
owner. A worker adapter copies immutable frames into its bounded inbox and
publishes preallocated terminal state. Every Actor frame must match both an
announced remote source instance and a live local target instance. Outbound
frames additionally require an exact active route token. The VM dispatcher
still performs Actor/export/codec checks. Missing or obsolete domain routes
discard late traffic; malformed announcements, catalog exhaustion and callback
failure fence the offending peer connection.

DOWN fences the route before calling the consumer. `cleaned(token)` must wait
for **all** workers to release that route's old queued/reserved/in-flight
buffers and clean pending calls/watches. Slots remain charged while retiring;
slot generations never wrap, and tokens also include SessionID. A new domain
instance can occupy another slot while the old instance retires: worker
adapters must process old terminals before new route/data events. A peer's
reconnect lease is ACKed only after its last retiring route is ACKed. Other
domains remain usable during a domain restart; other peers remain usable
during a connection failure. `stop/free` publish final terminals, and callback
contexts must survive through free.

Capacity is explicit: at most 256 local IDs per PeerBoot, 256 distinct domain
IDs per remote session, and 65,536 total active/retiring route instances
(default 4,096). IDs stay in the catalog after DOWN, preventing unbounded
domain-ID churn. A reconnect resets the remote catalog after cleanup. Route
lookup currently scans bounded arrays; this is not a throughput claim.
The bridge provides negotiated wire credits, reserved control headroom,
host per-channel quotas and round-robin service, and
provides direct in-memory worker-to-worker delivery for local domains; see
[local communication](PEER_SERVER.md#communication-between-local-domains).
The VM worker/CLI adapter is described in PEER_SERVER.md. These tests exchange authenticated host frames,
not language Actor values.

```sh
GOTOOLCHAIN=go1.27.1 make BUILD=build/peer-mux test-peer-mux
GOTOOLCHAIN=go1.27.1 make test-peer-mux-san
GOTOOLCHAIN=go1.27.1 make CC=clang-18 test-peer-mux-tsan
```

27 groups pass on Linux using both epoll and poll, with three independent
host/I/O-owner threads and fragmented real TCP. Coverage includes two domains
per peer, exact boot routing, domain restart while cleanup is delayed, shared
connection isolation, peer reconstruction with a fresh boot, all-route cleanup
gating, stale tokens, malformed controls, capability rejection, catalog/route
limits, callback failure and announcement OOM followed by recovery. ASan,
UBSan, LSan and Clang 18 TSan pass; the same targets pass on macOS 15 (kqueue
and poll). Separate-process Actor deployment is covered by
`test-peer-server[-tls]` and the multi-host tests, not by this test.

## Bounded inbox (implemented)

`inbox.h` defines an MPSC inbox with one consumer. `inbox_posix.c` implements
publication and lifecycle synchronization with a per-instance pthread mutex,
and wake readiness with a coalesced nonblocking pipe. It has no VM dependency
or mutable process-global state. The initial mutex implementation makes
admission, close and terminal state share one linearization point; changing
the queue algorithm is a later profile-driven optimization.

Ownership and limits:

1. The owner creates an inbox with an immutable, nonzero domain generation
   and finite item, byte, payload, producer and session limits.
2. A producer handle retains the inbox shell. Its creation checks the
   expected generation. A producer handle cannot be freed during a call
   through that same handle; separate handles can be used independently.
3. `server_message_reserve` reserves an item and `server_message_cost(length)`
   bytes **before** calling the host allocator. This includes the message
   header and payload, not malloc metadata or the kernel's pipe memory.
4. The reserving caller fills its exclusive buffer. `publish` always consumes
   the reservation: on success the queue owns an immutable buffer; on failure
   it frees the buffer and rolls back the reservation. `cancel` is the other
   way to relinquish an unpublished buffer. `post` combines these steps and
   copies the caller's input.
5. `take` transfers a bounded batch to the consumer without returning
   quota. Only `release`, after the allocator has freed the memory, returns
   item and byte credit. Deferred decoding and partial socket writes remain
   charged. The first frame may exceed a drain's soft byte budget to prevent
   starvation; the inbox's hard byte/payload caps always apply.

The configured producer count bounds handle memory. The inbox shell and the
session terminal array are allocated once; their size is bounded separately
by `max_sessions`. Allocation callbacks must be thread-safe, independent of
VM memory, and their context must outlive every reference. Reserve/post are
nonblocking with respect to queue capacity: `SERVER_FULL` is explicit, and
there is no unbounded retry or sleeping producer inside the API.

Optional `max_channels`, `channel_items` and `channel_bytes` enable per-channel
limits and frame round-robin scheduling. A channel key comprises `ServerTag`'s
channel ID/generation and source/target generations; it is a scheduling key,
not an authorization check. Channel kinds share FIFO publication order.
The fixed table (at most 65536 slots) is allocated with the inbox; slots are
assigned on demand and cannot be reused while reserved, queued or detached
buffers remain. Item/byte limits include message headers. `used_channels`,
`peak_channels` and `rejected_channel` expose occupancy and refusal reasons.
With `max_channels == 0`, global FIFO and the original inbox behavior remain.

Each registered session slot has a monotonically increasing generation,
sticky down state and a preallocated terminal record. A down notification
is available even when the data queue is full or allocation fails. The first
reason wins. Before reusing a slot, the consumer must take its terminal and
release **all** old reservations, queued frames and in-flight buffers. A
generation at `UINT64_MAX` cannot be reused. A late notification with an old
generation cannot affect a new session.

A consumer loop handles terminals before data, checks `message_current`
before delivery, releases each message, then acknowledges wake readiness:

```c
while (server_inbox_terminal_take(in, &terminal)) handle_terminal(terminal);
for (ServerMessage *m = server_inbox_take(in, 64, 256 * 1024), *next; m; m = next) {
    next = server_message_next(m);
    if (server_message_current(m)) deliver_on_owner_thread(m);
    server_message_release(m);
}
server_inbox_ack(in);
/* Drive a finite VM budget and check shutdown before sleeping. */
server_inbox_wait(in, timer_timeout_ms);
```

`ack` holds the same mutex as publication while draining the pipe. Pending
data, terminals or close rearm readability immediately, so a bounded drain
cannot strand the remaining work. A publisher arriving after the ack writes
a new wake byte. `inbox_posix.h` exposes a borrowed read fd for epoll/kqueue;
the caller must not read or close it directly.

`close` shuts admission and sets a persistent wake signal without allocating.
An owner can then drain or discard work. `free` discards queued messages and
relinquishes the owner's reference. Producers and already detached/reserved
buffers can outlive that call safely; they keep only the host shell alive,
and subsequent publication is rejected. The last reference destroys it.
The Unix carrier adapter closes its node ports, stops/joins its reactor,
then frees its receiving inbox. Multi-worker lifecycle orchestration is the
[fixed domain workers](#fixed-domain-workers-experimental-implemented)
controller below.

Verification:

```sh
make test-server
ASAN_OPTIONS=detect_leaks=1 make test-server-san
make CC=clang-18 test-server-tsan
```

Tests cover byte and item limits, detached batches, failed-allocation
rollback, a free blocked before quota return, close during allocation,
terminal delivery under OOM/full conditions, generation reuse, post-owner
buffer lifetimes, six concurrent producers with FIFO checks, wake races,
and concurrent publication versus shutdown.

## Budget nodes (implemented)

`budget.h` provides hierarchical host-buffer accounting. A node has byte and
item limits plus control headroom; `server_budget_reserve` charges the node
and every ancestor or nothing, and `server_budget_release` returns the
charge. DATA may not use any level's control headroom; CONTROL may. Owners
reserve before allocating and release after freeing, so a node's usage is
an upper bound on the live buffers it accounts for. Reserve/release are
lock-free (one CAS per level, rolled back on refusal) and may run under an
inbox or reactor lock; tree membership and the last-refusal record use one
leaf mutex. A rollback can make a concurrent reservation fail within one
frame of a limit, never exceed one. Each refusal is counted on exactly one
node; owners attribute refusals of their own equivalent limit with
`server_budget_refused`. Freeing a node that still holds a charge or a
child aborts.

An inbox with `budget_name` creates its own node (its item/byte limits)
under `budget_parent` and charges it with `budget_class`; the node lives
until the last inbox reference, so detached buffers that outlive
`server_inbox_free` stay accounted. `rejected_budget` counts ancestor
refusals. A reactor with `budget_name` creates a node from its TX limits and
control headroom: `reserve_data` charges DATA, the other writes CONTROL.
Without a name nothing changes; v1 `gogo-server --star` and `gogo-sim` pass none.
`budget_control_bytes/items` give an inbox node its own control headroom,
and `server_message_reserve_class` overrides the class per message. A
reactor with `rx_data` reads the first body byte before reserving each RX
frame and charges it DATA or CONTROL accordingly (the peer network marks
Actor frames DATA), so an inbound data flood cannot take control headroom.

`ServerBudgetConfig` holds the peer runtime's capacities with
`server_budget_config_set/format/check` for `KEY=VALUE` text; its defaults
equal the earlier constants. `gogo-server` exposes it as `--limit`, see
[resource budgets](PEER_SERVER.md#resource-budgets). Tests:
`make test-server` (`test_server_budget`, including an 8-thread
reserve/release run under TSan) and the budget groups of `test-peer-worker`.

## Connected-socket reactor (implemented, opt-in)

`server_reactor_new_owned` exposes the same engine without creating a thread.
Its sole I/O owner registers borrowed listener/connecting/controller fds
with generation-bearing watches and drives bounded `server_reactor_poll`
passes. Kqueue's separate read/write readiness is coalesced per external
watch before returning a watch-sized event array. `server_reactor_retired`
reports physical transport reclamation; consumer-buffer release and VM
cleanup remain separate conditions. The default threaded constructor and
its cross-thread submit/control contracts are preserved.

`reactor.h` provides an independently owned I/O thread, a bounded outgoing
inbox, per-connection byte limits, and complete length-prefixed incoming
frames. It has no VM pointers or dependencies. `poller.h` selects native
level-triggered epoll on Linux or kqueue on macOS; a portable poll backend
is available for tests. Linux (epoll, poll) and macOS (kqueue, poll) run
the same tests locally and in CI.

```sh
make vm
build/gogo-sim --board sticks3 --host-reactor application.ggb
make test-dist-reactor
```

`--host-reactor` implies host networking. Listener, dial and v1 handshake
still run on the VM owner. Once the node carrier takes a connected socket,
only the reactor reads, writes and closes that fd. `--host-net` keeps the
existing synchronous carrier; one VM still runs on one scheduler thread.
This flag does not implement peer v2, multiple workers, or TLS offload.

Ownership protocol:

1. The caller opens the destination inbox session and creates its producer.
   `attach` transfers the fd and producer on success only. Its connection
   handle is a slot plus a full 64-bit generation; receive starts paused.
2. `write` copies all bytes into bounded host storage before accepting them.
   Writes accepted during pending activation remain queued. Full/OOM and
   partial-write errors close admission for the whole session immediately;
   terminal state uses reserved storage. Acceptance does not promise delivery.
3. `resume_prefix` copies bytes already read by the previous owner, consuming
   them before reading the socket. The v1 adapter extracts the old VM pump's
   unfinished frame on its owner thread; no Actor buffer crosses threads.
   Prefix storage is charged against outgoing limits until consumed.
4. The reactor checks the 2- or 4-byte little-endian body length, reserves the
   **entire frame** in the receiving inbox, then reads the body. Quota full
   pauses socket reads. After releasing frames, the worker calls `kick` to
   retry credit. OOM, invalid length and truncated EOF fail the session.
5. The worker drains at most 64 frames/256 KiB per source pass. It alone
   invokes the dist codec or ends a node port. On orderly EOF it delivers
   previously completed frames before ending the link, preserving v1's
   synchronous input-before-EOF order. On other failures it discards queued
   old-session data. A replacement port cannot receive an older generation.
6. `stop` closes admission and wakes I/O; `free` stops and joins the thread.
   External callers must finish before `free`. Shutdown cancels reservations,
   frees outstanding buffers and closes descriptors; it never cancels a
   running thread. Inbox producer references protect late destination release.

Detached per-connection write chains remain charged until their last byte
is sent and storage freed. The default per-pass budget is 64 KiB per
connection/direction, with at most 16 received frames per pass. Stats expose
bytes, frames, partial writes, quota pauses, failures, active connections
and outstanding outgoing allocation charge. Length framing is transport
only; authenticated v1 sequence checking and value decoding stay on the VM.

The reactor acknowledges its command wake **before** checking external
attach/resume/credit state; unlike queued data, these flags cannot be rearmed
by the inbox's own pending predicate. Poller event tokens never repeat, and
old fd events retain their original connection generation. Current ready
token lookup and control/interest scans are linear in configured capacity;
indexing and batching need profile evidence before optimization.

Tests cover poll/native backends, fd reuse, paused reads, all takeover split
positions with 2/4-byte prefixes, read credit held by detached buffers,
short writes, partial-write failure, per-connection pressure/fairness,
receive/transmit/prefix OOM, concurrent close/stop during allocation,
generation churn, and producer lifetime after destination release. Hostnet
fixtures also exercise independent VM/reactor pairs on multiple owner
threads. Test commands above run the reactor as well as the inbox.

The EOF handling follows the documented possibility of hangup with unread
socket data: [Linux epoll_ctl](https://man7.org/linux/man-pages/man2/epoll_ctl.2.html)
and [Apple kqueue](https://developer.apple.com/library/archive/documentation/System/Conceptual/ManPages_iPhoneOS/man2/kqueue.2.html).

## Fixed domain workers (experimental, implemented)

`worker.h` / `worker_posix.c` provide a controller and one owner thread per
explicit VM domain. `make server` builds `build/gogo-server`, whose `--star`
mode is this entry point. It uses one shared v1 carrier reactor and an independent receive
inbox per VM. The existing `gogo-sim` and MCU startup paths remain available.

For a runnable example with the test bytecode:

```sh
GOTOOLCHAIN=go1.27.1 make BUILD=build/peer-runtime server worker-images
build/peer-runtime/gogo-server --star \
  --domain 10:build/peer-runtime/worker/domain.ggb \
  --domain 20:build/peer-runtime/worker/domain.ggb \
  --set 10:test.mode=busy --set 20:test.mode=timer \
  --cpu-limit 10:25 --budget 32 --memory-mb 64 --stats-ms 1000
# SIGINT/SIGTERM stops the remaining busy domain.
```

Each listed image runs its own `main`; domain IDs must be unique. `--workers`
(maintainer flag) is an optional count assertion, not permission to replicate an entry point.
Use `--config ID:FILE` for per-domain `key=value` settings or repeat
`--set ID:KEY=VALUE`. Duplicate keys and attempts to override `domain.id`,
`domain.boot` or `server.clock_us` are rejected. `sys.Config` exposes those
values to the VM. `server.clock_us` is monotonic microseconds since the
runtime was created, in plain decimal, read synchronously on the owner (no
message round trip). `sys.Config` asks for the length and then the value;
the length query reads the clock and the value read returns the same
reading, so the two agree when the clock gains a digit. It is a measurement
aid for benchmarks (`runtime/server/bench/peer`), comparable only between
domains of one process, and not a wall clock. Host threads are named for
per-thread accounting (`ps`, `/proc/PID/task/*/comm`, `perf`): `gogo-dN` for
the owner of domain N, `gogo-reactor` (v1 reactor), `gogo-io` (peer I/O
owner; with `--io-threads K` above 1, one per I/O shard: `gogo-io0` ..
`gogo-ioK-1`) and `gogo-blocking` (blocking pool).
The CLI limits each image to 16 MiB and their total to 64 MiB; the runtime
copies images and settings before starting workers. It supports 1–256
domains and at most 128 settings per domain. The default VM allocation limit
is 64 MiB per domain (`--memory-mb`), excluding host transport buffers,
copied images and thread stacks. Each domain's actor table holds 16384 live
Actors by default; `--max-actors N` sets it for every domain (the VM's
`vm.max_actors`; the config key itself is not read, since the server sets
the field). Actor and port PIDs share 65536 slots and each domain has 1024
ports, so `gogo-server` accepts 1..64512; `gogo-server --star` stops at 61440, below the
v1 node links' remote PIDs, as `gogo-sim` does (book 6.2). The runtime refuses
a larger `vm.max_actors` (`server_domain_max_actors`). A Spawn past the
table ends the spawning Actor (`OutOfMemory` in a compact domain,
`SystemLimit` in a wide one). The table costs 8 bytes per slot of VM memory,
plus 16 in a wide domain, charged to `--memory-mb`. A domain's storage is
given with `--fs` ([gogo/fs on server domains](#gogofs-on-server-domains-implemented));
the embedding API's `grant` / `fs_root` options are refused by this host.

The owner alone creates, loads, steps, stops and frees its VM. The default
step budget is 32 scheduler passes (configurable 1–4096). Idle workers wait
on control, hostnet readiness and timer deadlines. CPU limits use a 100 ms
window of thread CPU time, not wall time; after consuming the budget the
worker waits for the next window while still handling stop/probe requests.
This is a cooperative soft quota: a batch or blocking native callback can
overshoot it. It does not preempt arbitrary host code. The output callback
runs on owners and must return promptly; CLI output to a blocked pipe can
stall an owner. Blocking host work goes through the
[bounded blocking pool](#bounded-blocking-pool-implemented), never an owner.

`--io-cpu LIST` pins the I/O thread (peer `gogo-io`, star `gogo-reactor`)
to a CPU list (`ServerRuntimeConfig.io_cpus`, `server_cpu_list_parse`); the
runtime refuses a list `server_cpu_list_check` refuses (a CPU outside the
process's affinity, or a non-Linux host). In peer mode `--io-threads K`
(`ServerRuntimeConfig.io_threads`, 1..16, default 1) runs K I/O shards
([PEER_SERVER.md](PEER_SERVER.md#io-threads)); `--io-cpu` then takes one
list for every shard, or one per shard as `0=2-3;1=10-11`
(`io_shard_cpus[i]`; a shard without its own list uses `io_cpus`).

`--cpu ID:CPU` requests Linux thread affinity. `--numa ID:NODE` restricts the
worker to CPUs of that node, intersected with its allowed CPU set, before
VM allocation. If both are specified, the CPU must belong to that allowed
node set. This enables ordinary first-touch placement; it does not set a
strict NUMA memory policy or migrate pages. No binding is automatic. An
invalid placement fails only that domain; explicit placement on non-Linux
hosts currently fails with `ENOTSUP`. See the
[Linux thread affinity contract](https://man7.org/linux/man-pages/man3/pthread_setaffinity_np.3.html)
and the [kernel NUMA policy documentation](https://www.kernel.org/doc/html/latest/admin-guide/mm/numa_memory_policy.html).

Runtime lifecycle and observability:

- `new/start/restart/join/free` belong to one controller. Stop, stats and
  probe APIs are thread-safe until `free` begins. Their domain argument is
  the configuration **array index**, while emitted `id` is the configured ID.
- A terminal domain may restart with the same immutable image/config via
  the C API. Its boot increases without wrapping; old stop/probe requests
  return `SERVER_STALE`. `gogo-server --star` has no restart command; `gogo-server`
  rebuilds domains on `SIGHUP` and `--rebuild-on-usr1`
  ([PEER_SERVER.md](PEER_SERVER.md#application-lifecycle)).
- A load failure, placement failure or main Actor crash marks that domain
  failed and leaves other owners running. A normal main return permits its
  remaining Actors to finish. The CLI reports each terminal domain and exits
  nonzero if any domain failed, once all domains stop.
- A `gogo-server --star` domain is done exactly when `gogo-sim` would end: no Actor
  can run again (no runnable Actor, no pending timer, no port that can still
  produce an event). The server never posts to a domain, so it closes posts
  (`gogo_close_posts`) after start: a registered name does not keep a
  domain alive, as it does in a libgogo host with open posts. A v1 board
  domain whose node link ended therefore finishes, as under `gogo-sim`.
  `gogo-server` domains keep the embedding rule (registered services wait for
  peer calls).
  The entry marker lives on that Actor and is not inherited by Spawn;
  recycling its compact PID cannot turn a later child's crash into a main
  failure. The current host still adapts the VM's textual crash report.
- Worker `probe_ack` means its control loop responded; it does not promise
  business readiness or an Actor's progress. `step_calls`, `last_step_ns`,
  `cpu_ns`, memory use/peak and state give separate observations; the owner
  updates them (and reads its stop, drain and probe flags) without the
  runtime lock, so one snapshot may mix two consecutive steps. Reactor
  `probe_ack` is acknowledged only by the I/O thread; with I/O shards, the
  process line reports the smallest acknowledgment, so a probe counts as
  answered once every shard has seen it, and each `server ioN` line has
  its shard's own. A deliberately stalled
  owner is tested while the reactor and another owner continue responding.
- Stop wakes owners; each closes its own ports and releases its receive
  inbox. A borrowed reactor survives an individual owner's exit. Whole
  shutdown joins all owners before joining/freeing the reactor. There is no
  forced thread cancellation.

### v1 compatibility and the single-worker fallback

A v1 program runs unchanged as the one domain of `gogo-server --star`
(`--star --domain 1:IMAGE --config 1:FILE`; the node config keys as in
`GOGO_CONFIG`). `make test-dist-server1` runs the whole `tests/dist` v1
suite that way: every node `gogo-sim --host-net` would run (no VM flags, no
program arguments) runs as a `gogo-server --star` domain, the line prefix
`[domain 1/1] ` aside; boards on `gogovm_mcu` stay as they are. Peer mode
runs only wide images and refuses a v1 image at startup with
`domain N image does not require wide_identity`, with one worker or many.

`make test-dist-compat` checks the v1 star wire protocol across releases:
nodes of `COMPAT_REV` (default `e3c625a6`, before the peer runtime; its
gogo-sim, gogovm_mcu and CLI) and of the current tree in one star, each side
as the server. See
[the compatibility record](../../docs/plans/2026-11-30-peer-compat.md).

`gogo-server --star` uses v1 connections only. Peer v2 identities, one inter-peer
connection multiplexing domains, in-process cross-domain Actor delivery and
placement are peer mode ([PEER_SERVER.md](PEER_SERVER.md)).
The worker API is internal and experimental, not a new public libgogo
ABI commitment.

```sh
GOTOOLCHAIN=go1.27.1 make BUILD=build/peer-runtime test-server-workers
GOTOOLCHAIN=go1.27.1 make test-workers-san       # includes detect_leaks=1
GOTOOLCHAIN=go1.27.1 make CC=clang-18 test-workers-tsan
```

The 13 worker test groups cover multiple real VMs, timer/busy/idle isolation,
configuration, stop/restart generations, local failures, CPU throttling,
independent probes, repeated startup/shutdown, 4095 entry-slot reuses after
main returns, the domain lifecycle rule, the blocking pool and resolve port,
the actor-table cap, and Linux affinity. Go tests
run two TCP Actor servers and a busy VM in one process, plus CLI rejection
and lifecycle cases (including `--max-actors`). Hostnet tests verify that releasing one owner of a
shared reactor preserves another owner's connection. Normal,
ASan/UBSan (plus LSan on Linux) and Clang TSan runs pass on Linux and macOS.

## Bounded blocking pool (implemented)

[`blocking.h`](blocking.h) / `blocking_posix.c` run operations that cannot
be made nonblocking on a fixed set of host threads shared by all domains of
a runtime (design §8.1/§8.5). The representative operation is host name
resolution: the `resolve` port ([`resolve.h`](resolve.h)) and its library
`gogo/resolve` (book 10.3). `getaddrinfo` has no cancel and no nonblocking
form, it is genuinely useful on a server (hostnet has no UDP for
`gogo/dns`), and its input/output copy trivially: a name in, at most eight
IPv4 addresses out. The second user is gogo/fs
([below](#gogofs-on-server-domains-implemented)): op `SERVER_FS_OP`, the same
threads and per-domain share.

Ownership. A submit copies the input into a host task that also reserves
the output buffer; the pool thread sees only that task, never a VM. The
owner's port command records `(port index, full port incarnation, task id,
deadline)` in an owner-only table and the Actor waits in an ordinary
Receive, so its domain keeps running timers, I/O and other Actors. The
completion is published to the submitting **client** (one per domain
incarnation: index + boot) and wakes that owner through its control inbox.
Only the owner takes it, checks the client generation and the exact port
incarnation, and builds the `port.Post` answer. No existing synchronous
callback moved to a thread.

Bounds and refusals (checked and charged before allocation):

| Limit | Default | Refusal (`ServerBlockingRefusal`) | Program sees |
|---|---|---|---|
| `threads` (`--blocking-threads`) | 4 (1..64) | — | — |
| `queue_capacity` (`--blocking-queue`) | 256 waiting tasks | `QUEUE` (`SERVER_FULL`) | `errors.Busy` |
| `max_bytes` (queued + running + completed, header included) | 1 MiB | `BYTES` (`SERVER_FULL`) | `errors.Busy` |
| `client_tasks` per domain incarnation | 64 | `CLIENT` (`SERVER_BUSY`) | `errors.Busy` |
| `client_threads`: running tasks per domain (all incarnations, abandoned included) | threads − 1, at least 1 | waits in the queue | — (slower) |
| `max_input` / `max_output` per task (pool caps both at 64 KiB + 512 bytes, an fs piece and its request header; the runtime requires at least 253 / 32, and raises both to the cap when a domain has an `--fs` mount) | 1 KiB / 1 KiB | `ARGUMENT` (`SERVER_INVALID`) | `errors.BadArg` |
| budget hook `charge` (peer runtime: the `blocking` node and the process cap) | none | `BUDGET` (`SERVER_FULL`) | `errors.NoMemory` |

A resolve task holds at most about 420 bytes (header + name + 32 output
bytes).
`ServerBlockingConfig.charge/uncharge/refused` is the single hook through
which the unified budget charges each task. In the peer runtime
(`gogo-server`) the runtime installs it on a `blocking` child of the process
node (bytes = `max_bytes`, `--blocking-bytes`; items = domains ×
`client_tasks` + threads, the most tasks that can be outstanding; twice
the domains' share when gogo/fs is mounted, one client each), so the
pool appears in `--stats-ms` budget lines, `server_runtime_budget_next`
and `budget_refusal`; caller-supplied hooks are replaced there. The pool
checks its own limits first and reports those refusals to the node with
`refused` (program: `errors.Busy`); a refusal by the process cap comes from
`charge` (program: `errors.NoMemory`). `gogo-server --star` (v1) has no budget
tree and keeps the caller's hooks, normally none. `charge`
runs before allocation and may refuse; `uncharge` runs exactly once when
the task memory is freed, whichever thread frees it, and never after
`server_blocking_free` returns: free settles the charges of operations
still stuck in a detached thread on the caller's thread and forgets the
hooks, so the budget may be freed right after the runtime.
`server_runtime_blocking_stats` reports threads, busy threads, queued,
running and completed-not-taken items, held/peak bytes, peak queue, and
counters for submissions, every refusal reason, expiries, cancellations
(queued/running/completed), late drops and close drops; `--stats-ms`
prints them as `server blocking ...`.

Semantics:

- **Exactly one terminal per accepted task**: taken with a result, or
  cancelled by the owner (`server_blocking_cancel` returned true), or
  dropped with the owner's client. A client never sees another client's or
  incarnation's task.
- **Cancellation**: a queued or completed task is freed at once. A running
  operation cannot be interrupted; it is flagged
  (`server_blocking_canceled`) and its late result is dropped and counted
  when it returns. Until then it keeps its thread and still counts against
  its client's `client_tasks` and its domain's `client_threads`, also
  after the client closed and across a restart, so repeated timed-out
  lookups of one domain cannot take every thread. Closing a `resolve` port
  cancels its request.
- **Deadline**: the program's timeout (1..60000 ms) is enforced by the
  owner, a scheduler event source with `next_deadline`: at the deadline
  the Actor gets `errors.Timeout` and the task is cancelled. The pool also
  completes a task whose deadline passed before any thread started it with
  `SERVER_TIMEOUT` without running it, and frees such tasks first when the
  queue is full.
- **Late completion and restart**: stopping a domain closes its ports
  (cancelling their tasks) and then its client; results that arrive later
  are dropped as `late_dropped`. A restarted domain opens a new client with
  the new boot, so the old incarnation's completion has no path to it.
- **Shutdown** (§8.4): workers stop and close their clients first; then
  `server_runtime_free` stops the pool (queued tasks of live clients would
  complete with `SERVER_CLOSED`), waits `blocking_grace_ms` (default 1000)
  for running operations, joins idle threads and **detaches** threads still
  inside an operation. Threads are never cancelled; their charges are
  returned before free returns, and the last detached thread frees the
  pool without calling any hook. Such a thread holds no VM or runtime pointer; a
  custom `ServerResolveHook` and its ctx must outlive it
  (`server_blocking_detached()` reaches 0).

Each port carries one request at a time; a dropped answer (the owner's
mailbox over its quota) surfaces as `errors.Timeout` from the library.
The worker build raises `GOGO_MAX_SOURCES` to 6 for the extra event
sources (resolve, gogo/fs).

An op may have a `release` hook (`ServerBlockingOp.release`): it runs
exactly once per accepted task when the task's memory is freed (taken and
released, cancelled, dropped by a client close or stop, or late), outside
the pool lock, with `ran` telling whether the operation ran. gogo/fs drops
its file reference there, so a descriptor used by a stuck request closes
on that request's thread when it finally returns.

```sh
make test-server-blocking test-server-blocking-san
make CC=clang test-server-blocking-tsan
make test-server-workers     # + test-workers-san, CC=clang test-workers-tsan
make test-peer-worker
```

The 9 pool unit groups cover results and copies, every refusal reason and
creation cap, cancellation in each state, deadlines and expiry purge, client
generations, shutdown with detached in-flight operations, concurrent owners,
a budget freed right after free while an operation is still stuck, and the
per-domain thread share with cancelled operations and a restart. Worker
integration tests block a lookup inside the resolver while another domain's
timers and the same domain's other Actor keep running and the owner keeps
answering probes; stop and restart a domain with its lookup in flight and
check that boot 2 receives only its own answer; time out a lookup; free a
runtime with a lookup stuck in the resolver; and use the real `getaddrinfo`
for `localhost` (also from a wide `gogo-server` domain and through the
`gogo-server --star` CLI).
See the [plan record](../../docs/plans/2026-11-30-peer-blocking-pool.md).

## gogo/fs on server domains (implemented)

[`fs.h`](fs.h) / `fs_posix.c` and the non-blocking B_FS of
[`runtime/vfs/vfs.h`](../vfs/vfs.h) ("Non-blocking execution",
`GOGO_FS_ASYNC`, defined only for server builds) give a domain `/flash`
and `/sd` on host directories, with one rule boards do not have: **only
the calling Actor waits**. Its domain's timers, ports, peer traffic and
other Actors keep running while the medium works (book 9.8; design
`docs/plans/2026-12-01-host-async-fs-design.md`).

```sh
gogo-server --star --domain 1:app.ggb \
  --fs 1:/flash=/srv/app1/flash,quota=256m --fs 1:/sd=/srv/app1/archive,ro \
  --limit fs-open=128 --limit fs-timeout-ms=5000 --stats-ms 1000
```

- `--fs ID:/flash=DIR[,quota=BYTES][,ro]` (and `/sd`): the `fs_dir` sandbox
  of `runtime/embed/fs_dir.h` (walked from the root's fd, no symlinks,
  devices, FIFOs or `..`; a file with other hard links is not written).
  At startup every root must be a directory owned by the effective uid and
  not writable by group or others, and no two roots of the process may be
  the same directory or nest (`server_fs_root_check`); a refusal names
  the mount and the reason and the process exits 2. `quota` (k/m/g) bounds
  the bytes of the regular files under DIR, counted at startup. `ro`: Open
  Write/Append, WriteFile, Mkdir, Remove and Rename are `errors.Refused`.
  A directory name may not contain a comma.
- A domain's VM board names exactly its mounts: an image that requires a
  mount the domain lacks is refused at load ("image requires /sd"); a
  program without the requirement gets `NotMounted` for it, as today.
- `--limit fs-open=N`: files open at once per domain (1..4096, default
  64; boards have 4). The slot table grows on demand from 8. ReadFile
  holds one slot while it runs, WriteFile two (its temporary and a claim
  on the target). `--limit fs-timeout-ms=N` (default 0: none): a call not
  done after N ms returns `errors.Timeout`; a File it used is `Closed`
  from then on. The stuck request is not cancelled: until it returns, its
  slots, a WriteFile's claim on its target and its File keep the path
  Busy (another writer would race its late write), and then they are
  released (its descriptor closed, a WriteFile's temporary removed).
  Both modes accept these keys; `gogo-server limits` prints them.
- Path rules, `Read`'s 4096-byte limit, Busy, owner-only, Handoff and
  every error code are the board's (`lib/fs/fs.gg`), so a program behaves
  the same on a board, `gogo-sim` and a server domain: the golden fs
  programs print the same on all three (`make test-server-fs`).

How a call runs. B_FS decides on the owner thread everything that reads
the slot table (path rules, Busy, TooMany, Closed, owner-only) exactly as
the synchronous code does, reserves its slots, and submits a copy of the
backend call (a `VfsReq`: header + data) as a pool task. It then returns
`VM_BUILTIN_PARK`: the interpreter leaves `pc` on the BUILTIN and the
Actor waits (`RUN_WAIT`, as `Receive` does without a message). The pool
thread runs `vfs_exec` on host buffers only; the owner takes the
completion through a scheduler event source, wakes the Actor, and the same
instruction runs again and builds the result (Bytes, `[]string`, Info) on
the Actor's own heap, so quotas and `NoMemory` are the board's. Messages
still reach the waiting Actor's mailbox, but it handles none until the
call returns: book 9.8's writer-Actor pattern keeps a request-serving
Actor free of file waits.

Pieces. A request carries at most 64 KiB of data (`VFS_CHUNK`): a larger
Write, WriteAt, ReadFile or WriteFile is a sequence of requests, one at a
time, the Actor waiting throughout. WriteFile keeps its atomic
replacement (temporary, pieces, Sync, close, rename) and its rules: a
NoSpace part way leaves the old file and removes the temporary. ReadFile
gathers its pieces in a host buffer charged to the `fs` budget node
(peer runtime) and builds the Bytes once; a file the caller cannot hold
is `NoMemory` before it is read. `Read` reads at the owner's offset
(`pread`), so a result that does not fit leaves the position alone.

Bounds. Every request is a pool task: `--blocking-threads` and the
per-domain share (threads − 1) bound how many run at once for all of
resolve and fs; one stuck disk holds at most its domain's share. When the
pool has no room (queue, bytes, the client's 64 tasks) the call is
**queued on the owner** (FIFO, one entry per waiting Actor, VM memory)
and sent when completions free room, never `Busy`; only a refusal by the
unified budget (host memory) is `errors.NoMemory`, with nothing
allocated. There is no IOPS or throughput limit per domain.

Close, death, restart. A file handle is reference counted: the slot holds
one reference, each request one more, and whoever drops the last closes
the descriptor (normally a pool thread running the CLOSE request). An
idle File's Close frees its slot at once, as on a board. Closing a File
whose request is still pending (its owner killed while it waits) marks
the slot CLOSING: gone for the program, but still counted against
`fs-open` and still Busy for its path until that request returns (its
write may still land); a request still queued is then skipped without
touching the medium. A call whose Actor died is noticed when its
completion arrives (`late_dropped`), and what it held is released; an
unfinished WriteFile's temporary is removed then. Calls are found by the
caller's PID and an incarnation tag (`Actor.pad16` in server builds): a
new Actor that reuses a dead one's PID never finds the dead one's call.
With mounts, the runtime refuses a `--blocking-bytes` below one 64 KiB
request (`server_fs_request_cost`), which could never be admitted.
Stopping a domain detaches its calls and closes its pool client: queued
requests are dropped, running ones finish on their thread and close their
own descriptors; the stop never waits for the medium. A restarted domain
has a new client, so no completion of the old boot reaches it. The
`FsDir` of each mount lives as long as the runtime (and longer if a pool
thread is detached at shutdown, as op contexts do).

`--stats-ms` adds one line per mounted domain (summed over its boots):

```text
server fs domain=1 ops=1204 queued=0 running=1 queued_total=3 p50_us=32 p99_us=1024 bytes_r=4096 bytes_w=1048576 timeouts=0 late_dropped=0 cancelled=0 nomem=0
```

`ops`: calls that went to the pool; `queued` / `running`: waiting on the
owner for room / tasks in the pool now; `p50_us` / `p99_us`: whole-call
latency, as the upper bound of a power-of-two bucket; `late_dropped`:
completions whose Actor had died; `cancelled`: calls released early
(death, detach); `nomem`: budget refusals. `server_domain_fs_stats` gives
the same counters. Embedding hosts and tests may serve a mount with their
own `VfsBackend` (`ServerFsMount.backend`; called from any pool thread,
one call per open file at a time).

```sh
make test-vfs-async test-vfs-async-san && make CC=clang test-vfs-async-tsan
make test-server-fs test-server-fs-san && make CC=clang test-server-fs-tsan
```

`test-vfs-async` runs the whole B_FS test suite again through the pool
(same results as the synchronous run) plus the park/resume tests against a
gate backend that holds, delays and fails calls: parallel calls of two
Actors, order within one Actor, kill while waiting and while queued (slot
CLOSING, late result counted, no descriptor left), fs-timeout-ms, a full
pool queuing instead of Busy, a budget refusal that allocates nothing,
1 MiB pieces (WriteFile atomic until its rename, NoSpace part way), a
read-only mount, ReadDir in pieces, the slot table's cap and a detach with
a request stuck on the medium. `test-server-fs` runs domains on gated
directories: a medium held for 2 s while the same domain's 10 ms timer
fires (at least 150 times) and its Call latency stays put; a domain
stopped and restarted under a stuck request; fs-timeout-ms isolating a
stuck domain from another domain's file calls and lookups; configuration
refusals; and the golden fs programs on `gogo-server`, in the star and peer mode,
compared with `gogo-sim`'s output. Performance:
[plan record](../../docs/plans/2026-12-01-host-async-fs.md).

## Runtime baselines

```sh
GOTOOLCHAIN=go1.27.1 make BUILD=build/peer-runtime bench-runtime \
  BENCH_ARGS='-duration 3s -warmup 500ms -actors 32 -out build/peer-runtime/baseline.jsonl'
```

The output is JSONL: environment, bytecode fixture hash, then one result per
case. It records the compiler flags, executable hashes, Go version, CPU,
kernel, CPU set/quota observations, duration, warmup and workload parameters.
Missing platform measurements are marked unavailable. Keep the result file
with a comparison run; an exit failure invalidates the run, even when earlier
cases were recorded successfully.

| Case | Measured operation |
|---|---|
| `clock_overhead` | Empty operation plus the per-sample clock measurement; not subtracted |
| `scheduler_uniform` | One finite `vm_step` pass, with N compiled busy-loop Actors |
| `scheduler_hot` | One busy Actor and N−1 Actors repeatedly sleeping for 1 ms |
| `scheduler_sleepers` | N Actors sleeping for 1 ms, with real deadline waits and wake lateness |
| `local_send` | Local Send plus Receive of a 64-byte heap string, including allocation/copy |
| `codec_encode` | The v1 codec's sizing pass and write pass for that string |
| `codec_decode` | The v1 codec's sizing pass, Msg allocation, decode and Msg release |
| `remote_call` | Go wire client → gogo server echo Actor → client, authenticated TCP |
| `star_relay_call` | Go wire client → gogo relay → gogo leaf echo Actor → relay → client |

Core cases run the real VM/codec in a dedicated process, using a host allocator
that tracks allocations. Codec access is private to the benchmark build; no
production entry point was added. Network cases reuse the distribution test
launcher but propagate socket failures into counters. They include reference
client framing, HMAC and Go scheduling; they do not measure gogo caller-side
`actor.Call` library overhead. Payloads, transport and route lengths are
recorded, so comparisons must preserve these settings.

These are **closed-loop service baselines**: offered rate is the observed
attempt rate, with one outstanding operation, not an independently scheduled
arrival rate or a saturation test. A failure/timeout remains in both the
throughput denominator and the latency histogram. Timeouts do not reveal
whether a request or reply was dropped, so transport drops are unknown rather
than claimed zero. Open-loop overload/SLO tests remain part of final server
acceptance.

Histograms use constant memory with 32 subdivisions per power of two;
p50/p99/p99.9 are upper bucket bounds with at most 3.125% bucket width. Core
CPU time uses `CLOCK_THREAD_CPUTIME_ID` for its sole VM thread. Network cases
record Linux `/proc` per-thread CPU tick deltas for each VM and the client;
`CLK_TCK` is in the environment record. Threads exiting before the final
snapshot are listed as missing final samples. RSS is the process lifetime
high-water mark (including startup/warmup), not incremental VM memory.

No CPU pinning, power-management policy or exclusive machine access is
silently assumed. Short runs verify the fixture and provide a sample only;
they do not establish production throughput or tail-latency guarantees.

## Runnable wide peer workers

`make server` builds `gogo-server`, whose peer mode joins the static controller/domain
mux to wide VM owners. `--peer-config FILE` explicitly selects it;
`--star` is the compact v1 mode, and the two exclude each other. See [PEER_SERVER.md](PEER_SERVER.md)
for setup, the `gogo/peer.Door` API, budgets, shutdown and remaining limits.
`server_runtime_stop` on a peer runtime first runs the application drain
(`server_domain_drain` does it for one domain before `server_runtime_restart`);
see [Application lifecycle](PEER_SERVER.md#application-lifecycle).

## Local mode: one program on this computer (implemented)

`gogo-server [flags] APP.ggb [args...]` (what `gogo run` starts for
target host) runs one wide image as the single domain of a peer runtime
of its own: `platform/unix/server_main.c` makes a peer identity, an HMAC
key and a loopback listener (ephemeral port) in `$TMPDIR/gogo-server-*`
for the run and removes them at the end; `server_peer_bridge_passive`
keeps the domain from staying alive for peers, so it ends when its actors
can make no progress. `ServerRuntimeConfig.local` (`ServerLocalPorts`,
`worker.h`) adds the board ports a computer can emulate
(`platform/unix/server_local.c`: screen, GPIO, keyboard, battery, IMU,
infrared, microphone, speaker, fed from standard input as in gogo-sim),
lists `/flash` and `/sd` even unmounted, runs file calls synchronously
(no blocking pool), answers `sys.Args` (`ServerDomainConfig.args`) and
falls back to `$GOGO_CONFIG` for `sys.Config`. main's exit does not stop
the domain; its code is kept (`ServerDomainStats.main_code`) and becomes
the process's exit status, gogo-sim's table (book chapter 12, gogo run).
The ports' state is the process's, so there is one local domain per
process. Tests: `tests/dist/server_local_test.go` (`make
test-server-workers`), `make test-book`, `make test-examples`.
