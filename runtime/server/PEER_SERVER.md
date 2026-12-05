# Peer server

`gogo-server` in peer mode (`--peer-config`) connects the peer controller and domain mux to fixed VM
workers. Each domain owns one VM on one OS thread. A process has one peer
I/O owner and one authenticated TCP connection per remote peer, regardless
of domain count. This is an experimental server profile, with separate
images and wire format from the v1 profile of the boards and `gogo-server --star`.

This page is the guide, in the order the features were built. The
[peer runtime reference](../../docs/peer-runtime.md) collects every API,
option, limit, error and metric in one place, with capacity costs, kernel
socket buffer measurements, upgrade notes and the tested environment.

## Build and run

```sh
make gogo-cmd server
build/gogo build examples/peer_echo -o build/peer-echo.ggb   # target host: wide
build/gogo-server --peer-config /absolute/path/peer.conf \
  --domain 1:build/peer-echo.ggb --domain 2:build/peer-echo.ggb \
  --stats-ms 1000
```

The existing per-domain `--config`, `--set`, `--cpu`, `--numa`,
`--cpu-limit`, `--memory-mb` and scheduler `--budget` options still apply.
`--io-cpu LIST` (Linux) pins the I/O thread `gogo-io` to a CPU list such as
`2-3,18-19`: every CPU must be one the process may use, else it is a usage
error, and other systems refuse the flag. Put it on the cache group (CCD)
of the processes it exchanges the most traffic with: on loopback, an
unpinned I/O thread on the other CCD gave 19-21% fewer Calls than one
pinned next to the clients (phase 1 record). `--io-threads K` runs K I/O
threads ([I/O threads](#io-threads)); `--io-cpu` then takes one list for
all of them or one per thread, `0=2-3;1=10-11`.
`--max-actors N` (1..64512, default 16384) sizes every domain's actor table:
actor and port PIDs share 65536 slots and each domain keeps 1024 ports. A
Spawn past it ends the spawning Actor with `SystemLimit`.
`--blocking-threads N` (1..64, default 4) and `--blocking-queue N`
(1..65536, default 256) size the process-wide
[blocking pool](#blocking-work-and-host-name-resolution).
This entry supports 1..32 local domains and up to 32 historical domain IDs
per remote session. Domain IDs need not be consecutive; `peer.Door` takes
an `int`, so the library lookup API addresses nonnegative signed-int IDs.

A configuration for one host looks like this (replace the example values):

```ini
cluster=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
state-dir=/srv/gogo/peer-a
listen=10.0.0.11:4371
advertise=10.0.0.11:4371
security=experimental-hmac
psk-file=/srv/gogo/cluster.psk
peer=22222222222222222222222222222222@10.0.0.12:4371
peer=33333333333333333333333333333333@10.0.0.13:4371
```

Provision the state directory with mode 0700 and the PSK file with mode
0600. The PSK is 32 random bytes represented as 64 hex characters followed
by a newline. Every host has the same cluster and PSK, its own state
directory/address, and every other peer's persistent ID/address. Numeric
IPv4 addresses are required. The config itself must be a regular file,
owned by root or the running user and not writable by group/others.

On first start, the host creates `peer.id` in its state directory. Start
without `peer=` entries to obtain that ID, then add the other hosts and
restart. The example prints the ID from `sys.Config("peer.id")`. Existing
IDs must not be copied between live hosts. An exclusive state-directory
lock prevents two local processes from sharing one identity. Each process
start has a fresh `PeerBoot`; each embedded domain restart increments its
`DomainBoot`. For the precise provisioning/validation contract see
[`peer_config.h`](peer_config.h) and [`peer_host.h`](peer_host.h).

HMAC authenticates frames and membership under a shared cluster key. It
does **not** encrypt traffic or provide mTLS-style individual credentials.

## Mutual TLS

`make server` builds `build/gogo-server` with TLS (OpenSSL >= 3.0
development headers and pkg-config required). It supports explicit
`mutual-tls` and `experimental-hmac` configurations. A listener uses one
configured mode; it never detects or downgrades between protocols. A build
made with `make server PEER_TLS=0` has no OpenSSL and refuses
`security=mutual-tls` at startup, with no network fallback.
Use `PEER_TLS_CFLAGS` / `PEER_TLS_LIBS` to override pkg-config paths.

Create the effective-user-owned state directory (0700), then provision an
identity without starting workers or opening a listener:

```sh
build/gogo-server init-id /srv/gogo/peer-a
```

The command prints 32 lowercase hex digits, creates `peer.id` atomically if
absent, and returns the same ID on later calls. It refuses a live identity
lock or malformed/insecure state. TLS startup requires this identity to
already exist; a failed certificate check never replaces it.

Obtain a certificate from the cluster CA with exactly one identity URI SAN:
`urn:gogo:peer:CLUSTER_HEX:PEER_ID_HEX`. Both hex fields must be 32 lowercase
digits. The leaf must support client and server authentication and match
the private key. CN and DNS/IP SANs do not authorize the peer. For example,
in a fresh private credential directory, create a CSR using OpenSSL 3:

```sh
umask 077
peer_binary=/absolute/path/to/gogo/build/gogo-server
peer_cluster=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
peer_id=$("$peer_binary" init-id /srv/gogo/peer-a)
openssl req -new -newkey ec -pkeyopt ec_paramgen_curve:P-256 -noenc \
  -keyout peer.key -out peer.csr -subj /CN=gogo-peer \
  -addext "subjectAltName=URI:urn:gogo:peer:$peer_cluster:$peer_id" \
  -addext "extendedKeyUsage=serverAuth,clientAuth"
```

The CA must authorize the requested cluster/PeerID before issuing the
certificate and include those extensions in the resulting leaf. See
[OpenSSL req](https://docs.openssl.org/3.0/man1/openssl-req/). Install the leaf
followed by any intermediates as `peer.pem`, and the explicit trust anchors
as `ca.pem`. The server does not load system trust roots. The key must be
unencrypted, regular, owned by the effective uid, mode 0600, and have one
link. Credential files cannot be final symlinks; all path parents are trusted.

Replace the HMAC security/PSK lines in the host config with:

```ini
security=mutual-tls
tls-cert-file=/srv/gogo/credentials/peer.pem
tls-key-file=/srv/gogo/credentials/peer.key
tls-ca-file=/srv/gogo/credentials/ca.pem
```

`psk-file` is forbidden in TLS mode; TLS paths are forbidden in HMAC mode.
The cluster, static peer IDs/addresses, worker options and application entry
remain the same. Start with `build/gogo-server --peer-config ... --domain ...`.
TLS 1.3 and ALPN `gogo-peer/2` are mandatory; both sides validate certificates.
Only after certificate identity/allowlist checks does HELLO/READY negotiate
the exact boot, version and capabilities inside the encrypted channel.

Credentials are loaded once before owners start. To rotate them, install
the new files and restart while keeping `peer.id`. CA bundles can include
overlapping old/new roots (up to 32) for a staged trust rollout. Restarting
changes PeerBoot and invalidates old Actor addresses as usual. There is no
credential hot reload or CRL/OCSP checking in this adapter. In static mode,
removing a peer from configuration and restarting affected hosts ends its
authorization. Discovery mode admits identities certified by the configured
cluster CA; removing a seed does not revoke its certificate.
Keep certificate lifetime and CA issuance policy aligned with that boundary.

```sh
make test-peer-tls test-peer-tls-network test-peer-server-tls
make test-peer-tls-network-san test-peer-server-tls-san
make CC=clang test-peer-tls-network-tsan test-peer-server-tls-tsan
```

The TLS process suite runs the same three-process/two-domain Actor lifecycle
as HMAC, plus offline identity provisioning and credential/config refusal.
The transport suite covers malformed identity/ALPN/trust, half handshakes,
bounded pending connections, duplicate sessions, delayed cleanup, heartbeat
failure and new boots on reconnect. See the [TLS design and validation
record](../../docs/plans/2026-11-29-peer-tls.md).

## Automatic discovery

`gogo-server` can build a direct mesh from seed addresses, with no `peer=`
list. Provision each host's persistent identity and certificate as above.
On the initial host, add these lines to its TLS configuration:

```ini
discovery=bootstrap
peer-name=server-a
allow-peer-cidr=10.0.0.0/24
max-peers=64
max-discovery=4
discovery-ms=5000
member-ttl-ms=60000
```

On a joining host, use `discovery=join` and add one or more seed addresses:

```ini
discovery=join
peer-name=server-b
allow-peer-cidr=10.0.0.0/24
seed=10.0.0.11:4371
seed=33333333333333333333333333333333@10.0.0.13:4371
```

A seed is any discovery-enabled server. It supplies membership metadata;
Actor traffic uses authenticated direct connections between peers. A seed
without an ID pin learns the remote identity from its cluster certificate.
An optional ID pin must match that certificate. Discovery channels use
`gogo-discovery/1` independently of Actor connection ordering. Actor channels
remain `gogo-peer/2`, lower-PeerID dialed, one connection per peer.

Explicit IPv4 CIDRs are required in both discovery modes. They constrain
advertised/seed/candidate addresses and accepted source addresses; list
additional ranges for hosts behind a different source subnet. They do not
replace certificate authentication. There is no DNS, IPv6 or NAT traversal.
`peer=` entries may additionally pin initial candidates, within `max-peers`.
Static mode is the default; HMAC supports static mode only.

Limits/defaults: up to 16 seeds and 16 CIDRs; `max-peers` 1..256 (default 64),
`max-discovery` 1..min(32, max-pending) (default min(4, max-pending)),
`discovery-ms` 1..60000 (default 5000), `member-ttl-ms` between the discovery
interval and 600000 (default 60000). Names are optional, at most 31 ASCII
characters, alphanumeric first followed by alphanumeric, `_`, `-` or `.`.
They are metadata; `peer.Door` still resolves by PeerID and domain.

Seeds are polled periodically with jitter and bounded retry backoff. Learned
peer endpoints are also synchronized in round-robin order, at most one new
learned-peer exchange per ceil(discovery-ms / 3) milliseconds. Both use the
same bounded discovery pool and certificate checks. Each
exchange sends SELF, freezes a snapshot, transfers contiguous pages, and
ACKs only after the whole snapshot commits. Candidate metadata alone never
creates an Actor route: TLS, HELLO/READY and DOMAIN_UP are still required.
Direct sessions exchange owner SELF records and pin the exact live instance.
Changed records are sent as bounded DELTA batches on direct sessions: at
most three batches per tick, up to seven records each (or fewer for a smaller
negotiated frame), with ticks paced between 10 and 250 ms. TTL refresh alone
does not generate a new broadcast. Full snapshots repair missed increments.

Broadcasts reserve transport capacity before assigning a sequence number.
Queue/allocation refusal is counted in `delta_dropped` and retried at the
next tick without closing Actor admission. A successfully accepted frame
retains normal ordered delivery/failure semantics. Metadata expiry cannot
close a healthy Actor connection. Dynamic slots are
reused only after session, worker and retained-buffer cleanup; their
generation counters never rewind.

`--stats-ms` includes a separate business-peer count (temporary discovery
sockets also appear in the existing I/O count):

```text
server discovery=joined peers=2 members=3 syncs=1 served=0 failed=0 rejected=0 anti_entropy=1 delta_tx=2 delta_rx=2 delta_dropped=0
```

`joining` becomes `joined` only after a complete authenticated seed snapshot
commits. Until then it keeps retrying, even if some direct sessions work.
`bootstrap` explicitly permits starting a new membership view without seeds.
These states describe membership synchronization, not quorum or application
readiness. `members` counts live candidate instances, including self; `syncs`
counts committed pulls and `served` counts acknowledged snapshots.
`anti_entropy` counts completed pulls from learned endpoints; `delta_tx` and
`delta_rx` count accepted/merged batches, and `delta_dropped` counts local
broadcast admission refusals.

Run the basic functional checks with `make test-peer-server-discovery` and
`make test-peer-discovery`. They cover seed TLS paging/DELTA/ACK in both
identity orders and three-/four-process deployments with two VM domains each:
periodic discovery of a later node, multiple seeds, a chain of seed addresses
converging to a direct mesh, and leaf-to-leaf Actor Calls. The four-process
case also checks that a bootstrap node with no configured seeds completes
learned-peer anti-entropy and exchanges DELTAs. Normal seed departure also
checks exact-owner LEAVE/tombstones while retaining the other peers' direct
connection. Discovery also ran across two physical hosts and in the soak
pilots (joins, leaves and restarts under load); discovery under network
faults (seed loss during a partition) has not been tested.
Actor service-name lookup, domain name resolution and readiness are available
as described below. Service names are queried directly, never gossiped.

## Domain names and application readiness

Set `peer-name=worker-a` in either static or discovery mode. Names contain at
most 31 ASCII letters/digits plus `-_.` after the first character. An empty
name disables name lookup. Each process keeps its configured name until exit.

`peer.Resolve("worker-a", 2, 1000)` resolves that explicit domain's door.
Multiple connected instances with the same name return `errors.Exists`;
connections remain active and explicit PeerID lookup still works. A peer
that has announced its name keeps it even after all its domains go offline,
until its session ends. Names never grant uniqueness or leadership.

Applications call `peer.SetReady(true)` after initialization and
`peer.SetReady(false)` when stopping business admission. Each domain starts
false on every boot. `peer.ResolveReady(name, domain, timeoutMs)` and
`peer.WaitReady(peerID, domain, timeoutMs)` wait for this explicit state.
Clearing ready does not revoke existing PIDs or cancel work; the application's
request handler enforces admission. An [application drain](#application-lifecycle)
clears it for you and keeps it cleared for the rest of that boot. A successful SetReady means the local
state changed, with remote publication following asynchronously.

`peer.Status(peerID, domain)` reports name, full instance identities and
Known/Ready/Local. `peer.Peers(cursor, limit)` and `peer.Domains(cursor, limit)`
page live observations: start at 0, use limit 1..64, stop at next=-1. Peer
pages include authenticated name publishers even without live domains;
domain pages contain routable domains only. Pages are not an atomic snapshot.
They include this process and exclude unconnected gossip candidates.
New lookup APIs use uint32 domains and preserve uint64 DomainBoot values.

Worker peers now require DOMAIN_STATUS capability 512; old versions fail
negotiation explicitly. See the [wire, ownership and validation record](../../docs/plans/2026-11-29-peer-domain-status.md).

## Identity and candidate diagnostics

The I/O owner keeps bounded diagnostics of why peers are (not) connected.
They are observations only: recording or reading them never evicts, fences,
prefers or re-dials a session, and no third-party report can do so either.
Each entry has a kind:

| Kind | Contents |
|---|---|
| `candidate` | one per peer slot: PeerID, address and its source (`static`, `owner` = authenticated owner record, `relay` = third-party record, `inbound`), state (`idle`, `backoff`, `dialing`, `active`, `cleanup`, `inbound`, `no-address`), active PeerBoot, failures, retry deadline, last dial decision/reason and last terminal result |
| `seed` | each configured discovery seed, with the same decision/result fields |
| `member` | each discovery record: exact PeerID/PeerBoot, owner revision, name, first address, `verified`, `connected` (pinned live session), `left` (owner LEAVE tombstone) and TTL |
| `pending` | each unauthenticated connection: `connecting`, `tls`, `hello`, `handshake` or `discovery`, role (`dial`, `accept`, `seed`), known PeerID/boot, start time and deadline |
| `conflict` | both parties of a `peer-id`, `boot` or `name` conflict (below) |
| `decision` | aggregated dial/admission decisions: `allowed`, `deferred` (`backoff`, `pass-limit`, `pending-full`, `slots-full`, `cleanup`, `discovery-full`), `refused` (`address`, `pending-full`, `peer-slots`) and `failed` (with the PeerResult, such as `timeout`, `conflict` or `auth`) |

Conflict roles:

- `peer-id`: a connection claimed a PeerID whose lease is already active or
  claimed. It is rejected exactly as before; the entry keeps the active boot
  and the rival's address and boot. With HMAC the rival boot is the
  unauthenticated HELLO claim (`verified=0`). mTLS authenticates the rival's
  PeerID (`verified=1`) but rejects before HELLO, so its boot is all zeros.
  States: `suspect` when first seen; `concurrent` once the active session
  answers a heartbeat probe sent after an authenticated (mTLS) rival was
  seen against it (two live processes share the identity); `unverified` for
  the same evidence when the rival is only an HMAC HELLO claim, which anyone
  inside the allowed CIDRs who knows the cluster ID can send; `ended` when
  the active session ends without proof; `replaced` when a different boot,
  possibly the rival itself, then becomes active (a restart, including one
  behind a half-open connection); `same-boot` when the rival claims the
  active boot (a reconnect from the same instance). While the lease is only
  claimed by an authenticating connection, that claimant (its HELLO boot) is
  the first party; such an observation never becomes `concurrent` or
  `unverified`, and the rival activating later reads as `replaced`.
- `boot`: two verified, live owner records of one PeerID in discovery
  metadata, for example a seed that authenticated both processes.
- `name`: two authenticated sessions (or this process) announce one
  `peer-name`. `peer.Resolve` already reports this as `errors.Exists`.

Restarts normally produce no conflict: a killed process closes its sockets,
so the old session ends before the new boot connects. A rival is only seen
by a peer it connects to; an acceptor-only duplicate (higher PeerID than the
observer) is visible through discovery metadata instead.

`make test-peer-network` checks HMAC rivals (unverified, then a restart that
ends and replaces), a rival of a frozen claimed handshake that later takes
over (replaced, never a duplicate), 40-rival churn, a deferred dial and a
pending handshake timeout; `make test-peer-tls-network` checks an
authenticated `concurrent` rival; `TestPeerWorkersIdentity` (in `make test-peer-server[-tls]`) runs
duplicate-PeerID processes, a frozen half-open process replaced by a new
boot, and a seed relaying a second boot without evicting the healthy session.

`--stats-ms` prints every conflict and a summary line; add `--peer-diag all`
to print every entry:

```text
server diag kind=conflict state=unverified role=peer-id ... peer=...01 boot=4f1c... other_boot=9a07... other_addr=127.0.0.1:53110 verified=0 ... count=3 since_ms=812 age_ms=40
server diag_summary candidates=1 pending=0 conflicts=1 dial_attempts=0 dial_deferred=0 dial_refused=0 accept_refused=0 pending_timeouts=0 identity_conflicts=3 concurrent=0 unverified=1 replaced=0 conflicts_dropped=0 authenticated=1 disconnected=0
```

Each line has the same 24 `key=value` fields. Absent text is `-`, unknown
IDs are zeros and absent times are `-1`; `since_ms`/`age_ms` are the first
and last observation ages and `due_ms` is the time left to a retry, timeout
or TTL deadline. `pending_timeouts` counts connect, TLS, HELLO/READY and
discovery deadlines; `dial_deferred` counts transitions into a deferral.

C hosts page the same snapshot with `server_runtime_peer_diag_next` and format
it with `server_peer_diag_format`; gogo programs call
`peer.Diagnostics(cursor, limit)` (limit 1..64, next=-1 at the end). The I/O
owner publishes a double-buffered snapshot whenever an entry changes and at
least once a second, so pages are recent observations, not an atomic view.

Every table is fixed: one candidate per peer slot, configured seeds, the
member table (at most min(2*max-peers+1, 512)), one pending entry per
connection slot, 16 rival observations, 32 aggregated decisions and at most
one name conflict per peer. A full decision table replaces the least
recently seen entry. Unauthenticated (HMAC) rivals may use only half of the
rival table and never evict an authenticated one; among them one-shot
claims are replaced first, so a flood of random boots cannot displace a
rival that keeps reconnecting (`conflicts_dropped` counts evictions and
refused observations). The I/O thread builds the snapshot outside the bridge
mutex and holds it only to swap buffers. With several I/O threads, the first
(`gogo-io0`) reports everything above and its own pending connections, and
each other thread its pending connections; `peer.Diagnostics` and
`--peer-diag all` list them one after the other (a pending entry's `slot`
is then thread × connection slots + slot).
An entry is 208 bytes on 64-bit macOS/Linux; the two preallocated snapshot
buffers hold 2*(3*max-peers + max-pending + seeds + 2*members + 48) entries:
about 230 KiB with the discovery defaults (64 peers, 64 pending) and 0.86 MiB
at the 256-peer, 256-pending, 16-seed maximum. Static mode has no members.

## Public Actor services

```go
err := peer.Register("echo", actor.Self())
p, err := peer.Whereis(remotePeerID, 2, "echo", 1000)
p, err = peer.WhereisName("worker-a", 2, "echo", 1000)
err = peer.Unregister("echo")
```

Register accepts a live Actor from the current VM under a 1..128-byte name.
Each VM has at most 256 public names; duplicate live names return Exists,
capacity exhaustion returns TooMany. Dead targets are reclaimed on access.
Private `actor.Register` names remain private. Any local Actor may unregister
a public name; already issued PIDs remain valid until the target exits.
Registration does not set application Ready.

The library starts a separate public query Actor and a private supervisor.
The main Actor remains the application door. Directory Actor replacement
preserves names in the VM; domain restart clears them. Only local host-port
commands mutate the table; the remote directory only answers name queries.
Lookups share one 1..60000 ms deadline across resolution and Call. Missing
names return NotFound; peer name ambiguity returns Exists. Only read-only
lookup may retry a replaced directory, never business operations.

Worker peers require DIRECTORY capability 1024. Names occupy a fixed,
VM-charged table allocated on first registration (36 KiB on 64-bit Linux).
The table currently uses a bounded linear scan and the directory serializes
queries. See the [ownership, protocol and lifecycle contract](../../docs/plans/2026-11-29-peer-services.md).
The `gogo/node` facade is also available in wide images:

```go
node.Register("echo", actor.Self())
p, err := node.Whereis("worker-a/2", "echo", 1000)
```

The target must include `/domain` explicitly; a 32-hex PeerID can replace the
peer name. `node.Self()` returns `name/domain` (or `PeerID/domain` when no
name is configured). `node.Nodes()` lists other routable domains, including
those in this process, and uses PeerID/domain for unnamed or conflicting
names. It is a convenience live view; `peer.Peers/Domains` provide paged
observations with errors and full instance identities. `node.Unregister`
retains its void signature; use `peer.Unregister` when the error matters.

Build for target host (plain `gogo build`, the wide identity): the compiler
selects the peer facade and omits the legacy agent/handshake code. Compact
images (a board target) keep v1 and do not include peer functions. `node.Listen/Connect` and their Opt variants
return Unsupported in wide images because the host owns the transport.
`node.Subscribe` projects future domain transitions to Up/Down with stable
`PeerID/domain` labels and reports `node.EventsLost` if the subscription fails
or falls behind. `node.Disconnect` is v1-only and rejected in wide builds. See the
[profile and facade contract](../../docs/plans/2026-11-29-node-peer-facade.md).

## Domain event subscriptions

`peer.Subscribe() (actor.PID, error)` installs a cursor before returning and
sends future `peer.Event` messages to the caller. It does not enumerate
existing domains. `peer.Unsubscribe(subscription)` stops that observer;
already queued events remain identifiable by their `Subscription` PID.
The observer also exits when the caller exits.

`DomainUp`, `DomainDown` and `DomainChanged` carry the full peer/domain
instance in `State`. Changed describes name/status, Ready or public directory
changes. `Directory` is the query ActorID, zero when absent. Remote events
also carry the authenticated `Session`, connection incarnation and route
incarnation. Local lifecycle events have an empty Session and zero
Connection/Route; they do not describe individual in-memory channel pairs.
Up can precede the first name/Ready announcement. Ready is advisory, and an
event can already be stale when consumed.

The process keeps a fixed 512-record journal, without per-subscriber native
queues or polling timers. Sequence numbers are contiguous within the
observer process boot. A subscriber that falls behind receives `EventsLost`
with `Error == errors.Overflow` and its last delivered Sequence, then stops.
Re-subscribe and query current state; paged status and events are not an
atomic snapshot. Normal Actor mailbox/memory quotas still apply. Monitor the
subscription Actor if unexpected observer failure must be detected.

`node.Subscribe` omits the caller's current domain and projects Up/Down for
other domains, including local ones. Its labels always use `PeerID/domain`,
even for named peers, so name arrival/conflicts cannot change the label
between Up and Down. Its void API reports startup failure, event gaps or an
unexpected underlying observer exit through `node.EventsLost{Error}`. Use
`peer.Subscribe` when full instance identities or cancellation are required.
See the [event contract and verification](../../docs/plans/2026-11-29-peer-events.md).

## Actor placement through factories

`peer.StartFactory` publishes locally installed entry functions through the
domain service directory. `peer.ChooseFactory` probes explicit PeerID/domain
candidates using stable key hashing, run-queue load, or preferred/required
affinity. `peer.Create` sends one creation request to that exact factory PID;
the target VM executes a local SpawnLink and returns the child PID.
`actor.Spawn` continues to create in the caller's domain.

Selection is not a reservation or a singleton guarantee. The factory checks
its bounded child capacity and optional application Ready state again.
`Creation.Uncertain` distinguishes a failed Call that may have created a child
from an explicit rejection. Creation is never automatically retried or sent
to a replacement factory. Functions stay in the target VM; only an entry
identifier and codec-compatible arguments travel between domains.

The API also exposes local scheduler/allocator observations and per-factory
capacity/admission counters. See the [factory contract and runnable example](../../docs/plans/2026-11-29-peer-factory.md)
for quotas, load policy, deadlines, lifecycle, and remaining validation.

## Application entry

The main Actor is bound once as its domain door (ActorID 0), before any
identity is published. It can receive ordinary messages and Calls and
return service PIDs. Announcing the door means the VM can receive, not
that asynchronous application initialization is complete. Keep main alive
and implement application readiness in its request protocol.

```go
import "gogo/peer"

entry, err := peer.Door(remotePeerID, 1, 5000)
// actor.Call(entry, ...) can obtain an application service PID.
```

`Door` waits up to 1..60000 ms for an authenticated, announced domain. It
uses a temporary Actor and a private port, so it does not consume unrelated
messages in the caller's mailbox. Invalid arguments fail with `BadArg`;
missing routes normally return `NoConnection` (the outer Call may time
out under scheduler overload). Ports close when the helper exits.

Run the example on another host with `--set 1:example.target=REMOTE_ID`
to obtain a remote echo Actor and send a request. Built-in configuration
keys `peer.id`, `peer.boot`, `domain.id` and `domain.boot` cannot be
shadowed by user settings. Wide images require Ref64 and domain mux support
from their peers; compact node images remain on the v1 server.

`gogo-server` accepts only images that declare `wide_identity`. A compact image
fails at startup (`domain N image does not require wide_identity`; the
library returns `SERVER_INVALID` from `server_runtime_new`) instead of running
compact-compiled code under wide semantics. On the wire, `gogo-server` offers
and requires the wide identity profile (capability 2048) together with
Ref64. A compact-profile peer fails the handshake with `PEER_PROFILE` on the
wide side (an older peer reports an unknown required capability); the
attempt is counted in the network `rejected` statistic, no session or Actor
route is created, and nothing is downgraded. The accepting side, which reads
the dialer's HELLO before sending its own, also counts it in
`profile_rejected`; the dialer only observes the connection closing.

**Upgrade note: no rolling upgrade.** A `gogo-server` built before the wide
profile capability and one built after it never form a session (the old one
reports `PEER_CAPABILITY`, the new one `PEER_PROFILE`). Stop and upgrade all
hosts of a cluster together; there is no mixed-version mode. Compact images
must be rebuilt with `gogo build` for target host. See
[known issues](../../docs/known-issues.md#distributed-actors-gogonode). See the
[profile negotiation table](../dist/peer/README.md#identity-profile-negotiation).

## Communication between local domains

Use this process's PeerID to address a different fixed VM domain with the
same API. No static self-peer configuration or loopback connection is needed:

```go
import "gogo/sys"

id, _ := sys.Config("peer.id")
entry, err := peer.Door(id, 2, 5000)
// actor.Call(entry, ...) reaches domain 2 in this process.
```

The sender reserves space in the destination worker's bounded host inbox,
then encodes directly into that buffer. The receiving worker alone decodes
and delivers it. Local data does not pass through the I/O thread, sockets,
TLS or an extra host copy. Actor/heap pointers never cross workers, and the
same serializable value, PID/export and Ref rules apply as across peers.
Messages and Actor controls share the same ordered channel at the destination.

Each pair of local domains has an independent bidirectional channel. Its
session binds PeerID/PeerBoot, both DomainIDs/DomainBoots and a non-reused
generation. A domain exit closes admission immediately; replacement waits
for the pair's owners to clear Calls/watches and all reserved, queued and
detached buffers. Only pairs involving that domain are retired. Other local
pairs and network peers remain independent. After restart, resolve a fresh
door; old Actor addresses identify the old domain instance.

The host preallocates two route slots per pair (`N*(N-1)` total), separately
from network routes. At most 32 VM domains are supported. Local traffic
shares the destination's existing 256-item/2-MiB RX budget. A refused local
send fences that pair. Each channel also has its own host quota and round-robin
service, described below.
The current-domain door is also available and uses normal same-VM operations.

`--stats-ms` reports `local_channels`, `local_frames`, `local_bytes` and
`local_rejected` separately from socket counters. Frames/bytes count accepted
cross-VM payloads, not delivery acknowledgments. The basic one-process,
three-domain tests complete Send/Call/Reply, third-domain PID transfer,
Monitor/Link/Kill/Demonitor/Unlink and a controlled domain restart while
the I/O connection/frame/byte counters stay zero. `TestPeerWorkersSemantics`
checks that an in-process domain and a remote domain give identical results
(timeouts, late replies, exit reasons, dead targets), and the soak pilots
mix local and remote traffic under faults.

## Ownership, overload and shutdown

Workers only encode/decode on their VM owner. I/O sees immutable host
buffers and exact route/session tokens, never Actor or heap pointers.
Each worker RX queue and the process TX queue is bounded by 256 items and
2 MiB including message overhead by default (see [Resource budgets](#resource-budgets)).
Reserved and detached messages remain charged. These are host budgets,
separate from `--memory-mb` for VM memory.

The bridge groups frames by exact source/destination domain instances and
route generation. Each channel has a **64-item / 256-KiB** host limit within
the shared queue limits; reserved capacity includes codec scratch space even
when the encoded payload is smaller. A queue preallocates 256 channel slots
and assigns them on demand. The last buffer release reclaims a slot; taking
a batch does not return its item/byte credit. On 64-bit Linux the channel
tables add 16 KiB per inbox, or 528 KiB for 32 worker RX inboxes plus process TX.

Each drain takes one frame per nonempty channel in round-robin order and
retains its cursor across batches. This applies to process TX, remote ingress
and direct local traffic. Send/Reply and Monitor/Link/Kill/Down/Exit use the
same per-channel FIFO, so control signals cannot overtake earlier messages.
Fairness is by frame, with a 4096-byte maximum, rather than equal byte shares.
Remote channels require negotiated `CREDIT` capability. The sender requests
credit only for frames already in its bounded queue, up to 16 outstanding
units per channel. The receiver reserves actual maximum-frame buffers from
the destination inbox before granting credit. If storage is occupied, the
request waits; other channels continue. A worker releasing storage wakes the
I/O owner to grant pending requests (every I/O thread that is waiting for
storage, with several). Data without granted credit closes that
exact peer session. Older servers without CREDIT fail capability negotiation.

The network TX budget reserves one eighth of its item/byte capacity, and one
eighth of each connection's byte budget, for control traffic. Actor frames and
optional gossip cannot consume that headroom. Frames remain ordered on TCP;
headroom does not bypass already queued bytes or remove TCP head-of-line delay.
Wire reservation happens before sequence assignment: temporary TX pressure
keeps the original host frame queued without consuming a sequence number.
Accepted frames are never replayed after reconnect.

On 64-bit Linux, fixed flow descriptors add 48 KiB per receiver worker and
20 KiB for process TX, per I/O thread, separately from payload budgets. They
are assigned on demand (256 per worker RX and 256 process TX, per thread).
The conservative grant scheme adds a request/grant round trip for cold or
empty channels and reserves full frame capacity even for small payloads. Window and allocation optimizations
remain subject to later measurements. See the [wire contract and bounds](../../docs/plans/2026-11-29-peer-flow-control.md).

`--stats-ms` also reports `queue_frames`, `queue_bytes`, `queue_channels` and
`channel_rejected`: aggregate snapshots of process TX and worker RX inboxes.
Channels count occupied queue slots, including reserved/detached buffers,
not all established logical channels. Rejections count per-channel or channel
table exhaustion, including credit-reservation attempts waiting for storage;
these attempts do not imply dropped messages. Existing aggregate inbox
rejections include global limits. `credit_requests`, `credit_grants` and
`credit_received` count units; `credit_waiting` counts staged outgoing frames
without a grant, and `credit_buffers` counts reserved, not-yet-consumed grants.
`late_replies` counts Replies that arrived after their Call had completed
(timed out, or a duplicate Reply) and were dropped without failing the
session; a steadily growing value with few local timeouts means a peer is
answering old serials.

A send reserves the complete host buffer before encoding. Sender queue exhaustion
fences admission for the affected connection and fails it explicitly.
Terminal route state uses preallocated shared memory, independent of queue
space. A retiring route is acknowledged only after every attached VM has
removed its old pending Calls/watches and all reserved/queued/detached
buffers have been released. A blocked worker can delay reconnection of
that peer; other peers/domains continue. A domain restart is announced
without closing the peer's other domains.

`SIGINT`/`SIGTERM` first runs the [application drain](#application-lifecycle)
(skipped at once when no participant is joined). It then closes admission and
stops the VMs, while I/O drains already
accepted remote sends using the frozen source instances. Configure
`drain-ms=1000` in the peer file (1..60000 ms). The owner stops accepts,
dials and discovery, finishes queued sends, then sends one exact-owner LEAVE
per active connection and keeps reading until peers close or the deadline
expires. It then closes transports, joins owners and releases storage and
the identity lock. Repeated stop does not extend the deadline. LEAVE requires
capability 256; older worker peers are rejected during negotiation.

Periodic stats report `leave_received`, `leave_tombstones` and
`leave_unrecorded`; the final line also reports `drain_done`, `drain_timeout`,
`unflushed_frames`, `unflushed_wire_bytes` and `leave_sent`. Completion means
transport storage is released, not that remote business completed. At the
deadline remaining data is discarded, with no replay on a new session.
Stopping both ends may discard received/local messages. VM/native callbacks
remain cooperative: the transport deadline cannot cancel a stuck callback.
The embedding API can stop/restart one domain independently; `server_domain_drain`
and `SIGHUP` (below) do so gracefully. See the
[wire, lifecycle and basic validation record](../../docs/plans/2026-11-29-peer-shutdown.md).

## I/O threads

`--io-threads K` (1..16, default 1) runs K I/O threads, *shards*, instead of
one `gogo-io` ([design §7](../../docs/plans/2026-12-02-server-scaling-design.md#7-phase-3-io-shards)).
Each shard is a whole peer network for the connections it owns: its own
poller, sockets, TLS or HMAC, framing, credit, heartbeats, process TX queue
and flow tables, statistics and thread (`gogo-io0` .. `gogo-ioK-1`).

- **A connection belongs to one shard from its first byte.** Shard 0 owns
  the listener and hands each accepted socket, before reading from it, to
  the next shard in a weighted round robin (shard 0 once per round of
  2K-1, every other shard twice); a peer this process dials is dialed by
  the shard its peer slot maps to in the same sequence. Nothing moves
  after that: a reconnect is a new connection and may land on another
  shard. So one busy peer uses one shard, about one core: K helps with
  several peers (a hub with many clients), not with one hot pair.
- **Peer-keyed state is shared** under one control lock: each peer's
  session lease (a rival connection for a peer may arrive on any shard and
  is refused as with one thread), candidates and dial backoff, identity
  diagnostics, membership and the count of pending handshakes (still at
  most `max-pending` for the process). A shard takes that lock at
  handshakes, failures and membership frames, not per frame.
- **Shard 0 also** runs discovery, anti-entropy, the diagnostics snapshot,
  the local domain pairs and the drain deadline; each shard sends gossip
  and LEAVE on its own connections, and a drain completes when every shard
  has drained.
- **Domains send to the shard of the route**: a worker queues a remote
  frame on the TX queue of the shard that owns the route's connection.
  Traffic between local domains never touches an I/O thread.
- **Budgets** (above): each shard's queues get the full limits, under one
  parent per kind with the configured total.
- **Statistics**: `--stats-ms` prints `server ioN connections= rx_frames=
  tx_frames= rx_bytes= tx_bytes= busy_ms= probe_ack=` per shard, so an
  imbalance is visible; `io_probe_ack` on the process line is the smallest
  shard acknowledgment.

Placement: without `--io-cpu` the OS places the shards. With it, give each
shard its own CPUs (`0=2,18;1=3,19;...`) on the cache group of the domains
and peers it serves most; with 4 shards, one core each gave 7% more Calls
on the 16-client case below and nothing measurable on the others. Each
extra shard costs a thread and about 0.6 MiB of resident memory (idle,
with 64 configured peers), and its queues are charged to the budgets.

Measured on the Ryzen host (16 cores, loopback mTLS, 64-byte Calls, the
server on 8 cores and the clients on 6; [record](../../docs/plans/2026-12-02-server-scaling.md#phase-3-io-shards)):

| Calls/s | 1 I/O thread | 2 | 4 |
|---|--:|--:|--:|
| one server, 16 client processes (16 connections) | 62.8k | 125.8k | 285.5k |
| one server, 4 client processes (the clients' threads saturate) | 63.5k | 129.0k | 235.7k |
| two processes, 4 domains each (one connection) | 70.9k | 65.5k | 70.2k |

Calls between local domains do not change with K (they never use an I/O
thread).

## Application lifecycle

The transport drain above only flushes what was already sent. The application
drain in front of it lets services stop admitting work, finish what they
accepted and acknowledge, under one absolute deadline. Each domain boot moves
through these states (reported as `lifecycle=` in the CLI domain lines and as
`ServerDomainStats.lifecycle`):

| State | Meaning |
|---|---|
| `running` | normal operation |
| `draining` | admission closed: Ready withdrawn and announced to peers, `peer.SetReady(true)` returns `Closed`, no new participant can join, factories refuse `Create` with `Closed`; participants are notified stage by stage |
| `flushing` | domain drain only: every participant acknowledged (or the deadline passed); waits until this domain's accepted sends have left the host queues |
| `quiesced` | process stop only: this domain finished; it keeps running until every local domain is quiesced or terminal, then the transport freezes, VMs stop and the transport drain/LEAVE above runs |
| `stopped` | the VM was torn down |

Applications take part with `gogo/peer`:

```go
watch, err := peer.WatchDrain(0) // stage 0..3; fails with Closed once draining
// ... later, in the caller's mailbox:
case peer.Drain:            // Watch, Stage, Deadline (an actor.Now value)
    refuseNewWork = true    // or check peer.Draining() on each request
    // finish in-flight requests, then:
    peer.DrainDone(msg.Watch)
```

Stage 0 participants are notified first; stage *n* only after every
participant of the lower stages called `DrainDone` or exited (an exiting
participant counts as done). A typical split is front-door admission at 0,
request workers and factories at 1, flushing/storage at 2.

**Factories join only when asked.** While its domain drains every factory
refuses `Create` with `Closed` (`Creation.Uncertain` is false; nothing was
created) and `ChooseFactory` skips it. A factory *participates* only with
`FactoryOptions{Drain: true, DrainStage: n}`: it then acknowledges stage *n*
when its last direct child has exited. Without `Drain` (the default) a factory
never delays a drain, stop or rebuild; its children run until the VM teardown.
A participating factory's children must finish on their own or call
`WatchDrain` at a stage **no higher than the factory's**: a child at a higher
stage is not notified until the factory acknowledges, and the factory waits for
the child, so the drain runs to its deadline. Children that serve indefinitely
must watch the drain themselves.
`peer.Draining()` and `DomainStatus.Draining` (local domains only) report the
state; remote peers see Ready=false (a `DomainChanged` event), not a separate
draining flag, and `WaitReady`/`ResolveReady` return `Busy`.

The drain never rejects transport traffic by itself: requests that still
arrive reach the application, which answers them (the test application replies
`errors.Closed`). In-flight Calls complete normally because the transport stays
open during the application phase. Do not clear readiness by hand before the
drain if peers must still see the domain as ready for in-flight replies; the
drain withdraws it.

**Deadline.** `app-drain-ms` (peer file, default 5000, 1..600000) bounds the
whole application phase. At the deadline the VM is torn down regardless of
unacknowledged participants (`drain_timeout=1 drain_pending=N`). Teardown runs
no Actor code: Actors that trap exits (`actor.TrapExit(true)`, which ignore
`actor.Shutdown`) and CPU-bound Actors end with it as well, since the scheduler
returns to the worker every `--budget` passes. Only a native host callback that
never returns can delay it (as for the transport deadline). Remote peers then
see `NoConnection` Down/Exit for monitored and linked Actors, as for any domain
exit. `actor.Kill(factory, actor.Killed)` remains a forced stop, not a drain.

**Triggers.**

- `SIGINT`/`SIGTERM`: process stop. The final line adds `app_drain=1
  app_drain_timeout=0|1 app_drain_pending=N`. A peer observes the Ready
  withdrawal before the owner LEAVE. Repeated signals neither extend nor
  shorten the deadlines.
- `SIGHUP`: rolling rebuild of the running domains, one at a time: drain with
  the `app-drain-ms` deadline, restart with a new boot (`server rebuild
  domain=N old_boot=B boot=B+1`), then wait up to `app-drain-ms` for that boot
  to run and call `SetReady(true)` (`server rebuild_ready domain=N boot=B+1`)
  before the next domain drains. Domains that already ended are not restarted.
  If the rebuilt domain ends or is not Ready in time, or a restart fails, the
  rebuild stops with `server rebuild_failed domain=N boot=B reason=...`
  (`not-ready`, `ended`, `restart`), the process keeps serving, and its exit
  status becomes 1. Applications that never set Ready cannot be rolled.
- `SIGUSR1` with `--rebuild-on-usr1 ID` (opt-in): the same rebuild for domain
  ID only. A request that arrives during a rebuild of either kind waits for it
  to finish; a stop discards it; an ended domain is not restarted. Without the
  option `SIGUSR1` keeps its default action.
- Runtime threads (workers, including rebuilt ones, the I/O owner and the blocking pool) block
  asynchronous signals whatever the caller's mask, so process signals reach
  only the controlling thread.
- C: `server_domain_drain(runtime, index, boot, deadline_ms)` (0 selects
  `app-drain-ms`; a later call can only shorten it; `STALE` for another boot,
  `CLOSED` when terminal or stopping) followed by `server_runtime_restart`;
  `server_runtime_stop` for the process path; `server_runtime_peer_drain_stats`
  reports `app_started/app_timed_out/app_deadline_ms/app_pending`.

**Rebuild guarantees.** A rebuilt domain is a new instance: the old door,
service and Actor PIDs fail (`NoConnection`), names, services, factories,
subscriptions and Ready start empty, and nothing is replayed into the new
boot. Restart is refused while the process stop is draining.

### Unknown results: idempotency and reconciliation

A drain bounds work; it does not make results certain. Treat these outcomes as
*unknown*, not as failures:

- a Call that returned `Timeout`, `NoConnection` or a Down while the request
  was in flight (the target may have executed it, and its reply was lost or
  late);
- `peer.Create` with `Creation.Uncertain == true` (the child may exist);
- any request outstanding when the target domain or process passed its drain
  deadline.

Recommended pattern:

1. **Give every side-effecting request an idempotency key** chosen by the
   caller (for example `tenant/order-id/attempt-group`), and make the handler
   record `key -> result` in the system of record *with* the effect. A repeated
   key returns the recorded result instead of executing again.
2. **Reconcile before retrying.** After an unknown result, query the owner of
   the effect by key (`GetResult(key)`), or for a factory child, ask an
   application-level registry (for example a child that registers itself
   under the key, or a factory protocol that returns existing children by key).
   Only retry when the owner reports the key absent, and retry with the *same*
   key.
3. **Do not treat a new boot as the old instance.** Re-resolve doors and
   services after `DomainDown`/rebuild; old PIDs never reach the new boot and
   the runtime never replays requests into it. In-memory state of the old boot
   is gone unless the application persisted it.
4. **Keep keys and results durable across rebuilds** when retries may cross a
   restart, and bound how long they are kept (the retry horizon).
5. **Single-owner effects need fencing**, not names or Ready: use an external
   lease/consensus and verify its token where the effect is written.

The runtime provides at-most-once delivery, exact instance identity and the
bounded drain; exactly-once execution is an application protocol on top. See
the [lifecycle record](../../docs/plans/2026-11-30-peer-lifecycle.md).

## Resource budgets

Every host buffer the peer runtime allocates for traffic is charged to a
node of one budget tree before allocation and released after it is freed:

| Node | Charges | Default limit |
|------|---------|---------------|
| `process` | everything below | unlimited (`process-bytes`) |
| `domain.<id>.rx` | one worker's RX inbox, incl. reserved credit buffers | 256 items, 2 MiB |
| `bridge.tx` | process TX inbox from workers to the I/O owner (per I/O thread, see below) | 256 items, 2 MiB |
| `net.rx` | network RX inbox (framed bytes from sockets); 1/8 kept for control | 4096 items, 16 MiB |
| `net.tx` | socket TX, incl. handshake/heartbeat/LEAVE/credit frames | 8192 items, 32 MiB |
| `tls` | 64 KiB per TLS session, from admission to free | sessions × 64 KiB |
| `discovery` | member storage of each discovery exchange | `max-discovery` exchanges |
| `blocking` | blocking-pool tasks (resolve lookups, gogo/fs requests): header, copied input, reserved answer | `--blocking-bytes` (1 MiB); items = domains × 64 (× 2 with `--fs`) + threads |
| `fs` | gogo/fs results gathered between 64 KiB pieces (ReadFile, ReadDir) | unlimited (the process cap applies); only with `--fs` |

With `--io-threads K` above 1, `bridge.tx`, `net.rx`, `net.tx` and `tls`
are parents that keep the configured totals, and each I/O thread has its
own child with the same full limits (`bridge.tx.0`, `net.rx.0`, `net.tx.0`,
`tls.0`, ...): a burst one I/O thread could take still fits on one busy
thread, and the parent bounds their sum. `discovery` stays one node.

A charge covers header plus reserved capacity, and stays while a buffer is
reserved, queued, detached for decoding/writing or waiting for credit.
Actor encoding reserves a full frame before encoding, so codec scratch space
is charged; decoding reads the charged RX buffer on the target worker. VM
heap memory (mailboxes, the 1024 pending Calls and 4096 watches per domain)
stays under `--memory-mb`; `max-calls`/`max-watches` size those VM tables and
are not host-buffer budgets.

Each queue keeps its own limit, and the process node bounds their sum.
Traffic is *data* (Actor messages and signals, which share one FIFO per
channel) or *control* (transport handshakes, heartbeats, credit grants,
LEAVE, membership and TLS/discovery admission). Inbound frames are classified
by their type byte, read before the RX buffer is reserved, so an inbound
Actor flood is data too. Data may not use the control headroom of any node:
one eighth of `net.tx`, `net.rx` and of each connection, and
`process-control-bytes` (default one eighth of `process-bytes`). Peer terminal state, domain stop and probes use
preallocated flags and need no budget at all. A per-peer limit is each
connection's TX (`connection-tx-bytes`); Actor traffic is domain × peer, so a
peer has no node of its own.

The phase-1 policy is unchanged: ordinary sends never block. A frame that
cannot be queued, whether its queue or the process cap refused it, fences
the whole peer session (or local domain pair) and fails its Calls and
watches. RX pressure pauses reading instead. A refused TLS or discovery
admission ends that attempt with `PEER_FULL`; dialing retries with backoff.
No `Busy` admission API exists yet.

Capacities are configured with repeatable `--limit KEY=VALUE` options
(decimal, with `k`/`m`/`g` binary suffixes for byte keys). Defaults equal the
previous fixed constants, so nothing changes unless configured:

```sh
build/gogo-server --peer-config peer.conf --domain 1:app.ggb --domain 2:app.ggb \
  --memory-mb 64 --limit process-bytes=96m --limit total-bytes=256m \
  --limit domain-rx-bytes=1m --stats-ms 1000
build/gogo-server limits --limit process-bytes=96m   # effective values
```

Keys: `process-bytes` (or `unlimited`), `process-control-bytes` (or `auto`),
`total-bytes` (0 = unchecked; otherwise at least `process-bytes` plus every
domain's `--memory-mb`), `domain-rx-items`, `domain-rx-bytes`,
`bridge-tx-items`, `bridge-tx-bytes`, `channel-items` (default 64),
`channel-bytes` (256 KiB), `net-rx-items`, `net-rx-bytes`, `net-tx-items`,
`net-tx-bytes`, `connection-tx-bytes` (256 KiB plus header),
`tls-connection-bytes` and the per-domain VM tables `max-calls`/`max-watches`.
Startup rejects inconsistent values and names the key: every queue must
hold one maximum frame (about 4.2 KiB) outside its control headroom, a
channel may not exceed its queues, and a connection may not exceed
`net-tx-bytes`. With mutual TLS and a finite `process-bytes`, the control
reserve must hold one `tls-connection-bytes` session plus two frames, or no
session could ever be admitted. `max-calls`/`max-watches` tables must fit
in half of each domain's `--memory-mb`. `total-bytes` requires a finite
`process-bytes` and a memory limit on every domain.

`--stats-ms` prints one line per node:

```text
server budget node=domain.1.rx parent=process used=0 peak=12600 limit=2097152 control=0 items=0 peak_items=3 item_limit=256 refused_data=0 refused_control=0
server budget_refusal node=process class=data bytes=4312 refusals=3
```

A refusal is counted on exactly one node: the queue whose own limit refused,
or the ancestor that did. `budget_refusal` is the most recent one.
The queue line adds `queue_rejected`, `budget_rejected` (refused by the
process cap), `fenced_full` and `fenced_nomem` (sessions/pairs actually
ended by a full queue or a failed allocation, not refused attempts); the
I/O line adds `tx_held_bytes`, `tx_connection_peak`, `tx_refused_connection`
and `tx_refused_shared`. Embedders use `server_runtime_budget_next`,
`server_runtime_budget_refusal` and `server_runtime_budget` (the process
node, under which another host component such as a blocking pool adds its
own child node with `server_budget_new`). A node whose charges were not all
returned aborts the process when it is freed.

The tree covers host buffers only. OpenSSL's real allocations are estimated
by `tls-connection-bytes`, kernel socket buffers are not counted (wire
credit bounds the Actor data they hold; see
[kernel socket buffers](../../docs/peer-runtime.md#kernel-socket-buffers)), and the
default process cap is unlimited. See the [budget record](../../docs/plans/2026-11-30-peer-budget.md).

## Blocking work and host name resolution

Domains resolve host names with `gogo/resolve` (`resolve.Lookup`,
`resolve.LookupAll`; book 10.3). The `resolve` port copies the name into a
task of the process-wide bounded blocking pool; a pool thread runs
`getaddrinfo` without any VM access, and the owning worker turns the
result into a message after checking the domain incarnation and the exact
port incarnation. A lookup stuck in a slow resolver blocks only its pool
thread: the domain's other Actors, timers and connections, and all other
domains, continue. The timeout (1..60000 ms) cancels the request; a late
answer is dropped and counted. A stopped or restarted domain never receives
an old lookup's answer.

The pool holds 4 threads, at most 256 waiting tasks, 1 MiB of task memory
and 64 outstanding tasks per domain by default; a full pool or domain share
answers `errors.Busy` at once rather than queuing without bound. One domain
runs at most all but one thread at a time, counting lookups that already
timed out but are still inside the resolver.
Task memory is charged to the `blocking` budget node (see
[Resource budgets](#resource-budgets)): the pool's own limits refuse with
`errors.Busy` and are attributed to that node; the process cap refuses
with `errors.NoMemory`. Size it with `--blocking-bytes N`.
`--stats-ms` prints `server blocking threads=... busy=... queued=...
completed=... held_bytes=... peak_bytes=... submitted=... refused_queue=...
refused_bytes=... refused_domain=... expired=... canceled=... late_dropped=...`.
At shutdown the workers stop first; the pool then waits up to one second
for running lookups and detaches (never cancels) threads still inside the
resolver. The full contract is in
[README.md](README.md#bounded-blocking-pool-implemented) and the
[plan record](../../docs/plans/2026-11-30-peer-blocking-pool.md).

### Files (gogo/fs)

`--fs ID:/flash=DIR[,quota=BYTES][,ro]` (and `/sd`) gives a domain host
directories; its gogo/fs calls run on the same pool (op `SERVER_FS_OP`,
the same per-domain share), so only the calling Actor waits while the
domain's other Actors, timers and peer traffic go on. Unlike a lookup, a
file call is never `Busy` for lack of room: it waits on the owner until
the pool has room; only the process budget gives `errors.NoMemory`.
`--limit fs-open=N` (64) and `--limit fs-timeout-ms=N` (0: none) are
accepted beside the budget keys and listed by `gogo-server limits`;
`--stats-ms` adds `server fs domain=...` lines. A drained or rebuilt
domain detaches its calls: requests still on the medium finish on their
thread and close their files, and no completion reaches the new boot.
Wide images use the same API and rules (Files are wide PIDs).
Details: [README.md](README.md#gogofs-on-server-domains-implemented),
book 9.8.

## Performance (measured, not guaranteed)

`make peer-bench` builds the servers and a load fixture
(`runtime/server/bench/peer`); `go run ./tools/peerbench -matrix full`
runs the matrix (1/2/4/8/16 domains; same-VM, cross-domain in one process,
loopback and LAN; HMAC and mTLS; closed-loop and fixed-arrival mixed load)
and writes JSONL with per-thread CPU, peak RSS, budget peaks, failures and
the host load. `-summary FILE` prints a table. Method, environment, profiles
and the full tables are in the
[performance record](../../docs/plans/2026-11-30-peer-performance.md).

These are short runs on two shared development machines (Ryzen 9 9950X
Linux, M3 Ultra macOS, Wi-Fi between them). They locate bottlenecks; they
are not capacity or latency guarantees. On the Linux machine, 64-byte Calls;
W is the number of domains (worker threads) per process, the cross-domain
row uses W/2 client and W/2 server domains (first column W=2) and loopback
runs W client domains against W server domains in a second process
(median of two 3 s runs at host load 3-10; a re-run at load 10-22 is in the
record):

| path (Linux, closed loop) | W=1 | W=8 | W=16 |
|---|--:|--:|--:|
| CPU loop, independent domains (ops/s) | 33.2M | 249M (7.5x) | 416M (12.5x) |
| same-VM Calls, 4 per domain | 470k | 3.54M (7.5x) | 6.08M (12.9x) |
| cross-domain, 16 Actors per client domain | 154k | 141k | 102k |
| loopback HMAC, 16 per client domain | 55k | 50k | 46k |
| loopback mTLS, 16 per client domain | 76k | 77k | 58k |

Independent per-domain work scales with workers. Anything that crosses
domains or the network does not, for three measured reasons:

- **Wire credit round trips.** A frame on an empty channel waits for
  `CREDIT_REQUEST`/`CREDIT_GRANT`, so a Call with nothing else in flight
  costs three network round trips and three frames per direction (loopback
  p50 ~60-70 us; ~19 ms over 5 ms Wi-Fi).
- **One I/O thread per connection** carries its socket, HMAC/TLS, framing
  and credit work; loopback throughput between two processes is about the
  same with 1 or 16 domains, and with 1 or 4 I/O threads. A server with
  several peers grows with `--io-threads` ([I/O threads](#io-threads)).
  With OpenSSL's SHA-256 (builds with TLS, since scaling phase 1)
  `experimental-hmac` is cheaper per Call than mTLS (77k against 65k
  loopback Calls/s at 4 domains on the Ryzen host).
- **Per-destination inbox mutexes** are the only locks a Send, Call or
  drain shares with other domains. The bridge mutex guards only route
  transitions (up, down, fence, retire), events, names and statistics;
  each message checks atomic route, connection and endpoint words instead
  (scaling phase 2). Cross-domain throughput grows with domain pairs:
  299k / 584k / 1.08M / 1.92M / 2.43M Calls/s at 1 / 2 / 4 / 8 / 16 pairs
  on the Ryzen host, where the inbox mutexes are 7-9% contended at 8-16
  pairs ([scaling record](../../docs/plans/2026-12-02-server-scaling.md#phase-2-the-bridge-split)).

The `--stats-ms` budget lines report peaks (`peak`, `peak_items`) that the
benchmark records as queue watermarks. 16 domains with 16 remote Calls each
filled the default 256-item `bridge.tx` queue exactly (a frame waiting for
credit keeps its 4.2 KB reservation); more concurrent remote sends would be
refused and fence the session, so raise `bridge-tx-items` accordingly.
Same-process traffic does not use the I/O thread.

On a quiet two-socket server (2 x Xeon E5-2650 v4, Broadwell, 24 cores,
Debian 13; [box-1 record](../../docs/plans/2026-11-30-peer-box1.md)) the
same shapes hold with lower absolute numbers: CPU loops 10.0M (W=1) to
137M (W=16, 13.7x), 203M at 24 domains (20.3x) and 235M with all 48
hyperthreads (two processes); cross-domain Calls 31k; loopback 10-16k.
Compute is 3-5x slower than on the Ryzen, messaging 5-11x, because a
syscall costs 489 ns there (Meltdown/MDS mitigations) against 41 ns.
`-matrix numa` compares pinned (`--cpu`, `--numa`) with OS placement:
independent domains need no pinning (within 2%), but domains that talk
to each other lose 13-27% across sockets (40% for a loopback Call between
processes whose domains sit on different sockets); keep them on one node
with `--numa ID:NODE`.

Actor capacity (`tools/peer-capacity.sh PROCS DOMAINS ACTORS`, Linux): an
idle Actor costs 168 B of VM memory and 172 B of RSS; the same server held
784 million idle Actors (380 processes x 32 domains x 64,510) in 134.5 GiB,
spawned at about 17M Actors/s and stopped in 2.7 s. Actors use no threads,
fds or mappings; see [capacity](../../docs/peer-runtime.md#capacity-and-memory-costs).

## Validation and limits

```sh
make test-peer-worker test-peer-server
make test-peer-worker-san
make CC=clang test-peer-worker-tsan
```

The C integration test runs three independent runtimes with two VM owners
each over real TCP. It controls a domain restart, a full runtime restart,
a blocked owner and queue saturation, and a VM startup memory failure.
The Go integration test runs three OS processes with two domains each,
strongly kills and gracefully restarts a process using its persistent ID,
and verifies Call/Monitor/Link cleanup, stale Actor/door rejection,
unrelated-peer progress, one connection per peer and clean shutdown.

Identity capacity: a wide domain keeps no per-remote-Actor or per-origin
table; its fixed costs are 152 B per route slot, 56 B per pending Call,
72 B per watch and 16 B per local Actor slot. ActorIDs, Ref64 serials, Link
serials and route tokens retire at their limits instead of wrapping. See
[identity capacity and churn](../dist/peer/README.md#identity-capacity-and-churn)
(`make test-peer-churn`, `GOGO_PEER_CHURN_SCALE=N` for longer runs).

These tests use one host. The two-host and fault-injection runs below add
cross-platform and partition evidence, and a three-host run adds a third
machine; none of them establish throughput or tail latency guarantees. Credit protects transport storage, not Actor mailbox capacity or successful
execution. There is still no durable delivery or production
supervision/release management. Ordinary-value self-Ref import remains
rejected by the existing codec and terminates that peer session: a Ref
cannot be echoed back into its origin domain as message data. Call/Reply authorization uses a separate path.

See the [integration plan and actual regression record](../../docs/plans/2026-11-29-peer-server-integration.md).

### Tested environment

Two physical hosts on one Wi-Fi LAN (ICMP RTT 4.5–10.6 ms), static HMAC and
mutual TLS, plus seed discovery:

| Host | Hardware | OS / poller | Toolchain |
|---|---|---|---|
| Mac Studio | Apple M3 Ultra, 32 cores | macOS 15.7.9, kqueue | Apple clang 17, OpenSSL 3.6, Go 1.27.1 |
| Workstation | AMD Ryzen 9 9950X, 32 threads | Ubuntu 24.04.3, Linux 6.17, epoll | gcc 13.3, OpenSSL 3.0.13, Go 1.27.1 |

`make test-peer-multihost` (with `GOGO_PEER_REMOTE`, `GOGO_PEER_REMOTE_ADDR`,
`GOGO_PEER_REMOTE_BUILD` and `GOGO_PEER_LOCAL_ADDR`) splits three processes
across both hosts in all four cross-host placements: direct A–C traffic while
B is killed or stopped and restarted with its persistent ID, old Actor and
door rejection, identical same-process and network Actor semantics, isolated
domain rebuild (`--rebuild-on-usr1`) on either host while the peer session and
the other domain stay up, padded traffic with budgets returning to zero, and
discovery join/bootstrap with the seed leaving. The single-host variants run in
`make test-peer-server[-tls]`.

`make test-peer-threehost` (also `GOGO_PEER_REMOTE2`, `_ADDR`, `_BUILD`;
`GOGO_PEER_REMOTE[2]_EXEC` prefixes remote commands, e.g. `taskset`) runs
one process on each of three physical hosts: the Mac, the workstation and
a wired Debian 13 server (2 x Xeon E5-2650 v4, gcc 14, OpenSSL 3.5). In
every rotation B is killed and stopped on each host in turn while A and C
keep their direct session, the discovery seed sits on each host in turn,
and each host pair runs the domain-rebuild, semantics and traffic
scenarios with HMAC and mTLS: 84/84 over three runs. Every pair crossed at
least one Wi-Fi hop; the pair with the lowest minimum RTT (server to
workstation, about 1 ms) carried 3-6x the traffic iterations of the
Mac–workstation pair despite worse jitter. See the
[box-1 record](../../docs/plans/2026-11-30-peer-box1.md#2-three-physical-hosts).

`tools/peer-netns-faults.sh` (Linux, sudo) runs processes in private network
namespaces and injects faults only inside them: wrong PSK/cluster/CA,
stalled handshakes beyond `max-pending`, two-way and one-way partitions,
40±20 ms delay with loss, Call timeouts shorter than the RTT, reconnect
storms with SIGKILL, channel saturation behind a slow consumer, remote VM
OOM and SIGTERM during traffic. It also runs with ASan/UBSan/LSan servers
(`SAN=1`). Observed limits: a partition is detected within
`heartbeat-timeout-ms` plus about 0.3 s; after a reconnect storm the static
dial backoff (up to 30 s, not configurable) bounds convergence; a burst of
more than 64 queued frames to one remote domain fences that session. See the
[multi-host and fault-injection record](../../docs/plans/2026-11-30-peer-multihost-faults.md).

## Soak test

`tools/peersoak` is a long-running mixed-load stability harness (not part
of `make test`). A Go driver starts a cluster of `gogo-server` processes on
one host (mutual TLS, discovery: node 0 bootstraps, the others join through
seeds n0/n1), each with three domains running `tools/peersoak/app`, and
injects faults while every domain generates load against every ready domain
of the cluster:

| Load (per domain) | What it checks |
|---|---|
| 2 callers: sequenced `Call`s to random doors | the reply echoes the exact request; the request carries the target PeerBoot/DomainBoot it resolved and the server rejects any other boot (`cross-boot`); per-stream sequence numbers never repeat at a server (`call-replay`); no stray late reply reaches the mailbox; the Call returns within its timeout + 2.5 s |
| 2 senders: 120-message `Send` streams with a 24-message window, half to the slow domain | sink sees N strictly increasing per stream (`send-replay` on a repeat or reorder, gaps reported); acks are monotonic |
| watcher: remote worker, `Monitor` + trapped `Link`, then `Kill` or normal exit | exactly one Down and one Exit per watch, within 27.5 s |
| creator: `ChooseFactory` with keyed placement over up to 6 domains, `Create`, call and stop the child | one outcome per create ID; a child reports its birth, so two births (`duplicate-create`) or a birth after a certain refusal (`refused-created`) are violations; `Uncertain` creations are counted |
| resolver: `resolve.Lookup("localhost")` and a missing `.invalid` name on the blocking pool | exactly one answer within the timeout |
| filer (`-fs` only; each domain gets `/flash` on a directory under `-out`): write a file of up to 128 KiB (WriteFile, or Open + Write + Sync + Close: several 64 KiB pieces), read it back, record it in a manifest | the read-back equals what was written (`fs-readback`), no write fails (`fs-write`), and a new boot finds the file its predecessor's manifest names whole (`fs-durability`: synced data survives SIGHUP rebuilds, kill -9 and restarts); one call within 10 s + 2.5 s |

The last domain of each process is the *slow consumer*: `--cpu-limit` (20%
by default) and a sink that sleeps 3 ms per message, so its mailbox, RX
inbox and the senders' credit fill without exceeding the 64-item channel
limit (the window is application flow control; unbounded sends would fence
the session by design). Each domain participates in the application drain
(stage 0) and acknowledges after stopping its load.

Faults, one at a time every `-fault-every` (40 s mean): `hup` (SIGHUP rolling
rebuild of a random process, all domains must report `rebuild_ready`), `kill`
(kill -9 and restart after 1-4 s with the same identity), `term` (graceful
SIGTERM: exit 0, `app_drain_timeout=0`, `drain_done=1`, then restart) and
`join` (a transient process joins or leaves through discovery). Node 0 is
never killed, so it carries the long-term memory trend.

Every `-quiet-period` (5 min, wall clock) the load pauses for `-quiet` (20 s)
and faults are kept out of a guard interval before it. In the second half of
the window every process that lived through it must report, at least once,
`used=0 items=0` for each `domain.N.rx`, `bridge.tx`, `net.rx`, `net.tx`,
the process node minus TLS sessions, an idle blocking pool and empty queues
with no credit waiting or reserved (`not-idle`). The RSS at the end of each
quiet window is compared with the first one after `-warmup` (10 min) of the
same process incarnation: growth above 25% + 48 MiB is `rss-growth`; above
`-rss-max-mb` (600) at any time is `rss-limit`. Other checks: a domain with
no completed operation for `-stall` (60 s) outside quiet windows and
rebuilds (`stall`), an unchanged `io_probe_ack` for 30 s (`io-stall`), a mesh
that is not full 45 s after the last membership change (`mesh`), any actor
crash line, `state=failed`, `rebuild_failed`, an unexpected exit, and any
sanitizer report.

```sh
make test-peer-soak                 # 3 minutes, foreground, frequent faults
make test-peer-soak-san             # the same with -fsanitize=address,undefined
# Detached long run (Linux: pinned with taskset; logs under /tmp/gogo-soak-*):
SOAK_CPUS=24-31 tools/peersoak/run.sh -duration 24h
SOAK_SAN=1 SOAK_CPUS=16-23 tools/peersoak/run.sh -duration 30m
```

`run.sh` builds, copies the binaries into the output directory, and starts
the driver with `setsid nohup`; `SOAK_FOREGROUND=1` waits instead. Driver
flags (`build/peersoak -h`) set the cluster size, intervals, thresholds,
enabled faults (`-faults hup,kill,term,join`) and application settings
(`-set soak.call_gap_ms=2`). The default cluster uses about 1.5 CPU cores
and under 100 MiB RSS on Linux (about 4 cores and 0.7 GiB with sanitizers).

The output directory holds:

- `summary.txt` / `summary.json`: verdict, violations by kind with examples,
  faults, quiet checks, operation outcome totals per role (for example
  `call ok=... noconn=... closed=...`, `create uncertain=...`, `sink gaps=...`),
  per-process incarnations, rebuilds, peak RSS, quiet-window RSS series with
  its least-squares slope after warmup (KiB/hour; node 0's is the 24-hour
  trend) and budget peaks. `exit-status` is 0 on pass and 1 on any violation.
- `timeline.jsonl`: one JSON object per event (`t` seconds since start,
  `ev`): `node_start`/`node_exit` (with the final drain fields), `fault`,
  `rebuild`/`rebuild_ready`, `quiet_check` (`not_idle` lists what was never
  idle), `rss_baseline`, `violation`, `warning`, `gap` and a per-process
  `sample` every minute (RSS, ops per domain, VM `mem_peak`, budget peaks,
  queue/credit counters, blocking pool).
- `nodes/nN.I.log`: the non-periodic output of incarnation I of process N
  (periodic `--stats-ms` lines are parsed, not stored).

`grep '"violation"' timeline.jsonl` locates failures; the node log of the
named incarnation has the surrounding output. Outcomes such as `noconn`,
`timeout`, `closed`, `uncertain` and send `gaps` are expected around faults;
they are counted, not violations. See the
[soak record](../../docs/plans/2026-11-30-peer-soak.md) for pilot results.
