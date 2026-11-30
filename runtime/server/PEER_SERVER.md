# Static peer server

`gogopeer` connects the static peer controller and domain mux to fixed VM
workers. Each domain owns one VM on one OS thread. A process has one peer
I/O owner and one authenticated TCP connection per remote peer, regardless
of domain count. This is an experimental server profile, with separate
images and wire format from the default `gogoserver`/ESP32 v1 profile.

## Build and run

```sh
make gogo-cmd peer-server
build/gogo build -actor-identity wide examples/peer_echo -o build/peer-echo.ggb
build/gogopeer --peer-config /absolute/path/peer.conf \
  --domain 1:build/peer-echo.ggb --domain 2:build/peer-echo.ggb \
  --workers 2 --stats-ms 1000
```

The existing per-domain `--config`, `--set`, `--cpu`, `--numa`,
`--cpu-limit`, `--memory-mb` and scheduler `--budget` options still apply.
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

## Ownership, overload and shutdown

Workers only encode/decode on their VM owner. I/O sees immutable host
buffers and exact route/session tokens, never Actor or heap pointers.
Each worker RX queue and the process TX queue is bounded by 256 items and
2 MiB including message overhead. Reserved and detached messages remain
charged. These are host budgets, separate from `--memory-mb` for VM memory.

A send reserves the complete host buffer before encoding. Queue exhaustion
fences admission for the affected connection and fails it explicitly.
Terminal route state uses preallocated shared memory, independent of queue
space. A retiring route is acknowledged only after every attached VM has
removed its old pending Calls/watches and all reserved/queued/detached
buffers have been released. A blocked worker can delay reconnection of
that peer; other peers/domains continue. A domain restart is announced
without closing the peer's other domains.

`SIGINT`/`SIGTERM` closes admission, wakes owners, stops their VMs, joins
workers and I/O, then releases host storage and the identity lock. The
embedding API can stop/restart one domain independently. The CLI currently
stops the whole process; it does not expose a domain-restart admin API.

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

These tests use one host. They do not establish throughput, tail latency,
NUMA scalability or partition behavior on three physical Linux machines.
There is still no mTLS, dynamic discovery, per-domain credit/fairness,
local in-memory cross-domain routing, durable delivery or production
supervision/release management. Ordinary-value self-Ref import remains
rejected by the existing codec and terminates that peer session: a Ref
cannot be echoed back into its origin domain as message data. Call/Reply authorization uses a separate path.

See the [integration plan and actual regression record](../../docs/plans/2026-11-29-peer-server-integration.md).
