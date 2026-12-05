# Peer v2 protocol, sessions and Actor messaging

These internal host-only modules implement work package 06's primitives
and the session/messaging core of 07 in the [development plan](../../../docs/plans/2026-11-29-peer-runtime-plan.md).
They are deliberately in a subdirectory: existing v1/MCU source wildcards
do not link them. They now encode/decode real VM values and deliver mailbox
blocks, authenticate experimental HMAC sessions with mutual READY, and install
native-wide messaging and remote Actor signal hooks with explicit route/export/pending admission.
Three real VMs run compiled Actor programs over TCP in the integration test.
The [host startup library](../../server/README.md#peer-host-startup)
now parses static peer configuration and owns persistent identity/OS entropy.
The [static network controller](../../server/README.md#static-peer-network-controller-implemented-library)
performs real listening/dialing and authentication on one process I/O owner.
The domain/worker adapter is available through `gogo-server` (peer mode);
see [server usage](../../server/PEER_SERVER.md).
`gogo-server --star` still uses v1. Static mTLS is implemented; the independent
[membership core](../../../docs/plans/2026-11-29-peer-discovery.md) provides
candidate records, owner revisions and transactional paged snapshots.
Multi-seed discovery, bounded gossip and learned-peer anti-entropy are wired
into the TLS server; see the server usage document.

## Identities

`Peer128` is 16 opaque bytes, compared bytewise for equality and canonical
connection direction. Numeric or lexicographic ordering of a boot is never
a freshness decision. PeerID, PeerBoot, cluster ID and session ID must be
nonzero. `server/peer_host_posix.c` provides persistent PeerID creation,
an exclusive process lock, random PeerBoot and per-attempt CSPRNG nonces;
the socket-free protocol module never creates these values itself.

| DomainInstance field | Offset | Bytes |
|---|---:|---:|
| PeerID | 0 | 16 |
| PeerBoot | 16 | 16 |
| DomainID | 32 | 4 |
| DomainBoot | 36 | 8 |

DomainID zero is allowed; DomainBoot zero is invalid. Appending a u64 ActorID
or RefSerial makes a 52-byte identity. ActorID zero is the domain door.
RefSerial zero is invalid here: the language's zero Ref has its own value
tag. Integers are little-endian; C struct padding is never serialized.
Identity readers require exactly the specified byte count and do not change
their output on failure. Serial widths are not silently narrowed.

## HELLO and capability negotiation

The HELLO record is exactly 112 bytes, including its u32 length prefix. It
is a transcript input, **not proof of authentication**. `session.c` supplies
the HMAC proof and READY state machine described below; calling negotiation
alone cannot admit traffic.

| Field | Offset | Bytes / value |
|---|---:|---|
| Body length | 0 | u32, 108 |
| Magic | 4 | ASCII `GGP2` |
| Version | 8 | u16, 2 |
| Role | 10 | u8, dialer=1 / acceptor=2 |
| Authentication mode | 11 | u8, TLS=1 / HMAC=2 |
| Offered capabilities | 12 | u64 |
| Required capabilities | 20 | u64, subset of offered |
| Maximum complete frame | 28 | u32, 256–4096 |
| Cluster ID | 32 | 16 bytes |
| PeerID | 48 | 16 bytes |
| PeerBoot | 64 | 16 bytes |
| Nonce | 80 | 32 nonzero-as-a-whole bytes |

Capabilities currently assign bits 0–7 to full identities, Ref48, Ref64,
domain multiplexing, float values, transport heartbeat, membership exchange
and channel credit; bits 8–10 add owner LEAVE, domain status and service
directory publication; bit 11 is the wide identity profile (below). The worker server requires these four capabilities; older peers
without this capability are rejected during negotiation. Unknown optional bits are ignored;
unknown required bits fail negotiation. Both sides must offer full
identities and at least one shared Ref width. Negotiation intersects known
capabilities and picks Ref64 when shared, otherwise Ref48. A host may only
advertise a capability its VM/transport actually implements; the current
compact registry supports Ref48, not a Ref64 VM object. The negotiated
maximum frame is the smaller offer. Cluster mismatch, equal PeerIDs (even
with different boots), equal roles, and authentication-mode mismatch fail.
There is no implicit downgrade to HMAC or plaintext.

### Identity profile negotiation

Bit 11 (`PEER_CAP_WIDE`, 2048) declares the **wide identity profile**: every
domain behind the HELLO uses full 52-byte PID/Ref heap objects, no proxy or
origin tables, and Ref64 serials. Its absence is the **compact profile**
(bounded proxy/origin tables, Ref48), so compact HELLOs are unchanged on the
wire. The two never share a session:

| Case | Result |
|---|---|
| wide HELLO without bit 11 in *required*, or without Ref64 offered **and** required | `PEER_PROFILE` from write, negotiate and `peer_session_init*`; read accepts it structurally so the receiver's cluster, known-peer and PeerID checks report first |
| exactly one side wide (either role, either argument order), including a compact side that offers or requires Ref64 | `PEER_PROFILE` on both ends, before AUTH/READY, no lease claim |
| both wide | Ref64; negotiated capabilities include bit 11 |
| both compact | unchanged: Ref64 if shared, otherwise Ref48 |
| magic or version wrong | `PEER_VERSION`, checked first |
| cluster / PeerID / auth mode mismatch | `PEER_CLUSTER` / `PEER_CONFLICT` / `PEER_AUTH`, checked before profile |
| other required capability missing, or unknown required bit | `PEER_CAPABILITY` |

A peer built before bit 11 existed sees the wide side's required bit as
unknown and fails with `PEER_CAPABILITY`; the wide side reports
`PEER_PROFILE`. `peer_wire_init` refuses a wide negotiation that is not
Ref64. The dispatcher's `peer_dispatch_route_up` refuses any route that did
not negotiate bit 11 with Ref64 (`PEER_PROFILE`), so a compact or Ref48
session never reaches a wide VM; a compact `PeerCodec` refuses bit 11 in
both directions. The worker server (`gogo-server`) offers and requires bit 11
and Ref64, and refuses compact images at setup. There is no fallback mode.

Deterministic vectors (`test/vectors.py`, checked in `test_peer.c`): the
wide dialer HELLO with capabilities/required `0x805` is
`6c000000474750320200010205080000000000000508000000000000001000007777…`
(cluster/peer/boot/nonce as in the compact vector), and the wide session for
the vector pair is `3073838f27aaf429ca1e5c099a14d115`.

SessionID is the first 16 bytes of
`SHA256("gogo-peer-v2-session" || dialer_hello || acceptor_hello)`, where both
records include their length prefixes. This includes unknown optional bits
as well as required bits, roles, modes, limits, identities and nonces.
Deriving this value alone does not authenticate any of those claims.

## Frames

The complete-frame maximum includes the prefix and any authentication tag;
the body length excludes only the four-byte prefix. The hard limit is
4096 bytes. No parser allocates based on an advertised length.

| Field | Offset | Bytes |
|---|---:|---:|
| Body length | 0 | 4 |
| Type | 4 | 1 |
| Flags (zero) | 5 | 1 |
| Reserved (zero) | 6 | 2 |
| Source DomainID | 8 | 4 |
| Source DomainBoot | 12 | 8 |
| Target DomainID | 20 | 4 |
| Target DomainBoot | 24 | 8 |
| Direction's sequence | 32 | 8 |
| Payload | 40 | remaining bytes, excluding optional MAC |

Types 1–10 are SEND, REPLY, LINK, UNLINK, EXIT, MONITOR, DEMONITOR, DOWN,
GONE and KILL; both domain boots must be nonzero. Types 16–22 are READY,
PING, PONG, MEMBERS, DOMAIN_UP, DOMAIN_DOWN and LEAVE; all four domain fields
must be zero, with any described domain in the control payload. Unknown
types/flags/reserved bits fail. `dispatch.c` implements all ten Actor signal
types and exact domain/session/export admission, including door Link/Kill
rejection. `runtime/server/peer_mux.c` handles DOMAIN_UP/DOWN with an exact
12-byte payload (DomainID:u32 LE, DomainBoot:u64 LE). The authenticated
session supplies PeerID/PeerBoot; all four header domain fields remain zero.
DOMAIN_MUX is a mandatory negotiated capability for that controller.
Type 23 is CREDIT, with nonzero source/target boots just like Actor frames.
Its 8-byte payload is `kind:u8` (1=request, 2=grant), three zero bytes and
`count:u32 LE` (1..16). A grant reverses the header direction of the request.
Each granted unit reserves a real receiver buffer for the negotiated maximum
payload; consumed storage must be released before its capacity can be granted
again. Exact session and domain-instance checks apply to both directions.
Details and bounds are in the [flow-control implementation](../../../docs/plans/2026-11-29-peer-flow-control.md).
The network owner handles negotiated PING/PONG, MEMBERS and LEAVE. LEAVE
requires capability 256 and has exactly 40 payload bytes: PeerID[16],
PeerBoot[16], and nonzero revision:u64 LE. Both identities must match the
authenticated sender. It fences that exact session before recording the
owner tombstone; it cannot retire another boot or a third party. The worker
server requires this capability. See the [bounded shutdown contract](../../../docs/plans/2026-11-29-peer-shutdown.md).
A valid header is not authority to deliver a payload.

Type 24 is DOMAIN_STATUS (capability 512), handled by the mux. All four
header domain fields are zero. The 48-byte payload contains DomainID:u32 LE,
DomainBoot:u64 LE, ready:u8 (0/1), three zero bytes, and a NUL-terminated,
zero-padded 32-byte peer name. It updates an already announced exact domain,
never creates a route, and cannot rename a peer during its process boot.
The worker server requires the capability. Readiness is an application claim
independent of transport availability; see the [status contract](../../../docs/plans/2026-11-29-peer-domain-status.md).

Type 25 is DIRECTORY (capability 1024), handled by the mux. Header domain
fields are zero. Its 20-byte payload is DomainID:u32 LE, DomainBoot:u64 LE
and query ActorID:u64 LE (zero withdraws the directory). It only updates an
already announced exact domain. Reconnect republishes the current directory;
domain restart resets it. The worker server requires this capability. Service
names themselves are queried with ordinary Actor Calls, never gossiped. See
the [service directory contract](../../../docs/plans/2026-11-29-peer-services.md).

`PeerWire` has one owner, the reactor. Directions have independent sequences
starting at 1; reception must be contiguous. It refuses `UINT64_MAX` rather
than wrapping. Encoding consumes a sequence only after the whole frame fits
and is written. A later queue/socket failure must poison the session; callers
must not skip, roll back, retry or replay that frame. A bad complete incoming
frame poisons both directions. Stream assembly must deliver a complete frame
to the parser; it does not accept fragments or concatenate frames.

TLS mode omits a redundant MAC and may only consume authenticated TLS data.
HMAC mode uses the existing HMAC-SHA-256 implementation, truncated to 16
bytes, over:

```text
"gogo-peer-v2-frame" || SessionID || sender_role_u8 || complete_frame_without_mac
```

The encoded length already includes the MAC. The host must supply a session
key from an authenticated handshake. The MAC binds direction, length,
session, header, sequence and payload. HMAC mode does not encrypt data.
Tests check direction reflection, wrong session, every single-byte mutation
of a known frame, and sequence gaps/replays/exhaustion. `protocol.c` is a
wire primitive; the HMAC handshake is implemented separately in `session.c`.

## Authenticated session lifecycle

`session.{h,c}` is allocation-free, single-owner host code. All connections
to a configured remote PeerID share one `PeerSessionLease`, retained across
disconnects. The lower PeerID must dial; it reserves one outbound attempt
at initialization, including the authentication period. Additional attempts
return Busy. An acceptor authenticates claims before acquiring a business
lease; an existing CLAIMED or ACTIVE lease rejects a duplicate regardless
of boot ordering. A different boot is not evidence that a healthy connection
should be replaced.

The `peer_session_init` entry requires HMAC and a 32-byte random PSK. It provides
integrity and proof of shared-key possession, with no encryption or forward
secrecy; a key holder can impersonate another member. TLS is rejected by that
entry. `peer_session_init_tls` is reserved for a transport that has already
verified the exact local/remote certificate identities. The host factory
checks that the TLS connection belongs to its own credential context before
calling it. HELLO/READY and all subsequent frames stay inside that same TLS
channel; TLS sessions omit AUTH and the redundant per-frame MAC, while
preserving both READYs and every lease/boot/capability check. See the
[runnable mTLS server](../../server/PEER_SERVER.md#mutual-tls).
The host startup library supplies persistent identity and fresh OS entropy. Every
caller must supply a fresh CSPRNG nonce for each attempt; the low-level
protocol tests use fixed public vectors, while host tests use OS entropy.

Let `T = dialer_HELLO || acceptor_HELLO`, including length prefixes. Key
separation uses HKDF-SHA256's Extract and single-block Expand operations,
built on the existing HMAC implementation. See [RFC 5869](https://www.rfc-editor.org/rfc/rfc5869)
and [RFC 2104](https://www.rfc-editor.org/rfc/rfc2104).

```text
salt      = SHA256("gogo-peer-v2-handshake-keys" || T)
PRK       = HMAC-SHA256(salt, PSK)
auth_key  = HMAC-SHA256(PRK, "gogo-peer-v2-auth-key"  || salt || 0x01)
frame_key = HMAC-SHA256(PRK, "gogo-peer-v2-frame-key" || salt || 0x01)
```

The 60-byte AUTH record is `u32(56) || "GGA2" || role:u8 || zero[3] ||
SessionID[16] || proof[32]`. `proof` is HMAC-SHA256 with `auth_key` over
`"gogo-peer-v2-auth" || first_28_record_bytes`. Comparison covers the whole
record without an early exit. The PSK is erased after derivation, the auth
key after both proofs, and remaining keys on failure. Unknown optional
capabilities are still authenticated because the full HELLO transcript
feeds key derivation.

After both proofs, each endpoint claims its lease and submits a READY frame
with the 16-byte SessionID as payload. It is the first sequenced frame.
ACTIVE requires both a received valid READY and a submitted local READY;
merely preparing output cannot activate the session. The submission API is
`output/write -> transport accepts all bytes -> sent`, or `fail` on any
error. There is no retry or sequence rollback after preparing/submitting a
frame. Only complete records enter `receive`; early business frames, repeated
READY, wrong proofs, gaps/replays and malformed records close the session.
The owner services an absolute handshake deadline. After ACTIVE,
`runtime/server/peer_network_posix.c` schedules the negotiated heartbeat;
the socket-independent session core does not run timers itself.

### Transport heartbeat

`heartbeat.c` supplies deterministic, allocation-free probe state. Negotiated
`PEER_CAP_HEARTBEAT` gives PING/PONG an exact eight-byte nonzero u64 LE serial
payload. Header domain fields remain zero. Each direction's request serial
starts at one, increases contiguously, and never wraps. PONG echoes the exact
request payload. Invalid length, zero/exhausted serial, or repeated/skipped
PING is a protocol failure. A stale, duplicate or unsolicited PONG is ignored
and cannot clear a different pending probe. Authentication and replay checks
remain those of the enclosing session frame.

Each session has at most one outstanding probe. Only its matching PONG
establishes a round trip; incoming application traffic and peer-initiated
PING do not satisfy it. Probes continue during active application traffic to
detect asymmetric failures. Scheduling/encoding/timeout belongs to the same
I/O owner as sockets and security, with no VM callback. The timer starts when
preparing a probe for bounded queue submission, so measured RTT includes local queue/scheduling
time, not just wire latency. Submission failure fences the exact session.

The owner drains available socket responses before declaring a probe timeout.
Detected owner scheduling delays can extend a pending deadline by at most
one configured timeout in total; repeated stalls cannot extend it forever.
Stats expose observed RTT, local lag, probes, stale PONGs and timeouts.
This is transport liveness, not worker/application readiness or a perfect
failure detector. Current probes share the connection's bounded queue;
reserved control credit/fairness is still part of the domain-channel work.

Failure fences the exact `(lease generation, SessionID)`. The generation
and outbound-attempt counters never wrap. The lease becomes reusable only
after `peer_lease_cleaned` is called for that exact generation/session,
**after all affected domain owners have cleaned queued data and their
pending/watch/export state**. A new connection can authenticate while
cleanup is outstanding but gets no READY. Late close/cleanup callbacks
cannot release a replacement session. This API supplies the gate; VM cleanup
and its acknowledgments must still be integrated by the dispatcher.

A lease shared by several owner threads (gogo-server's I/O shards, where a
rival connection for a peer may arrive on another thread than the active
session) names a `PeerLeaseGuard`, a lock the owners share. Every lease write
(dial reservation, claim, ACTIVE, fence, cleaned) and every read by a session
that does not hold the lease happens inside it; the holder reads its lease on
every frame without it, because no other session writes a held lease. With
one owner thread the guard is NULL.

Validation includes independent Python AUTH/READY vectors, full HELLO/AUTH
byte mutations, reflection/replay, out-of-order frames, timeout/counter
boundaries, duplicate attempts and delayed cleanup. Real loopback TCP tests
use the existing reactor with 7-byte writes and 17-byte I/O budgets on epoll
and poll. Three peers exchange direct frames; losing/rebooting B leaves A-C
operational, and B's replacement waits for cleanup. These are transport
frames, not remote Actor Send/Call/Reply. This original test keeps its session
controller outside the I/O thread. The newer `server/peer_network` library
combines session security and socket framing on one I/O owner; its domain/
worker dispatch adapter remains pending.

```sh
make test-peer-session
make test-peer-session-san
make CC=clang test-peer-session-tsan
python3 runtime/dist/peer/test/session_vectors.py
```

## Compact registry and capacity gate

`registry.c` uses bounded caller-owned arrays. Only the VM's owner mutates
them. `route` must return a fully authenticated, READY, unfenced route for
the **exact** DomainInstance and its current SessionID. `alive` checks a
local PID on that owner. No VM/Actor/heap pointer is stored by the registry.

- Local exports map monotonically assigned u64 ActorIDs to live local PIDs.
  ID zero maps only to the configured door. Actor exit must remove the
  mapping before a local slot is reused. Returning an unknown/dead export
  gives `PEER_STALE`; a new export never takes its old ActorID.
- Imported PIDs map full identity plus session to compact proxy terms.
  Third-party PIDs require their own direct ready route. A full table returns
  `PEER_FULL`, with no eviction. Reconnect with uncleaned old proxies returns
  `PEER_STALE`; the host must finish pending/watch failure before invalidation.
- Proxy generations are 1–4095. After the last generation the slot retires
  permanently. Old terms cannot alias later proxy entries. Session/domain
  cleanup is idempotent and matches exact identities, leaving other routes
  and all Ref origins untouched.
- Compact Ref high16 is a local origin handle, low48 its serial. Handle 0
  names self; foreign handles 1–65535 are append-only for the VM lifetime,
  including disconnected origins. Forwarding expands the handle back into
  the full identity. Ordinary-value import of the current local domain's Ref
  is always `PEER_FORGED`; valid replies need an independently checked
  caller/serial/instance/session path. Serials above 48 bits are rejected.
- This registry must be initialized once per fresh VM lifetime. Restarting
  a node agent cannot reset it while old terms survive. `peer_vm_attach`
  enforces the Ref48 allocation boundary for the bound VM.

With the existing 32-bit term, proxy slots occupy `[0xF000, port_base)`.
Default 1024 ports leave 3072 simultaneous proxies per VM, including doors.
Even zero reserved ports cannot exceed 4096. Historical origin pressure is
independent: 1024 remote domain instances, each rebuilt daily, consume 65535
handles in roughly 64 days if all new instances' Refs are imported. The
existing local Actor slot generation also wraps after 12 bits; a larger
export ID does not fix stale local PID aliases.

For the design's large, long-lived server deployment, **wide PID/Ref support
is a production admission requirement**. Work package 06-W must audit and
implement host object representation, identity resolution, equality, type
checks, mailbox copies, GC, printing, builtins and embedding/bytecode feature
contracts. Compact mode remains useful for bounded prototype tests, with
explicit limits; it is not the final capacity answer. The remaining
integration is still pending and is not hidden behind a larger hash table.

The first 06-W value kernels now live in `runtime/vm/wide.{c,h}` behind the
default-off experimental `GOGO_WIDE_IDENTITY` flag. They use 56-byte immutable
heap objects holding the complete identity, with distinct Actor/port/Ref
kinds. GC, cross-module mailbox copies, EQ/NE, TYPEIS, B_CMP and printing
are tested, including 5000 simultaneous PID values and 65537 Ref origins.
The compact VM path rejects these objects; native wide VMs now use the full
identity codec without proxy/origin slots. Internal native
lifecycle helpers now keep 48-bit per-slot incarnations for Actor/port IDs,
retire exhausted slots, resolve full local addresses in O(1), and reject
stale values after actual compact PID wrap. Door binding is once per domain.
Ref64 is now used by `heap_new_ref` under the native wide policy. Local
MakeRef/Monitor/Down/SendAfter/CancelTimer/Demonitor/Call/Reply Ref paths
are tested, including full-origin validation and counter exhaustion. Down
reserves and charges its larger Ref at monitor creation, so exit needs no
allocation. Local PID builtin boundaries now cover Self/Spawn/code.Spawn,
Send/Call, names, signals and port operations, with full Request/Down/Exit
From fields and GC/OOM rollback. Wide PortEvent tokens now retain full slot
incarnations, and driver messages carry complete port identities. Tests include
actual 4096-slot-reuse cycles, GPIO events, message size/accounting and real TCP
Accepted/Chunk/Done/Closed messages. Additive experimental `gogo_port64` APIs
now preserve full incarnations through host callbacks, emit/close and poster
queues. The old 32-bit ABI is unchanged; wide VMs refuse legacy driver opens.
Tokens remain paired with their issuing VM/poster, not cross-VM addresses.
Tests cover failed opens, 4096 reuse cycles, quota/handoff, concurrent VM
destruction, and an actual compiler-generated gogo program. Current native
holders have been audited: lazy net subscriptions retain full incarnations,
and the worker entry marker belongs to its live Actor instead of a saved
compact PID. Mic Chunk admission includes the extra wide From words.
The image/embedding contract is now available experimentally. Compile with
`gogo build` for target host (or `compiler.CompileWithOptions`) to
require `wide_identity` and format 15.9, and include own-struct wire shapes
without requiring a `gogo/node` import. When imported, `gogo/node` now
selects its peer service facade in wide images; compact images keep v1 and
their minimum format. `sys.WideIdentity()` describes this compile-time
choice. Wide Listen/Connect return Unsupported; Disconnect is explicitly
rejected. Subscribe projects the bounded peer event stream to Up/Down and
reports EventsLost on failure or a gap. Use peer.Subscribe for complete
instance/session identities; see the [event contract](../../../docs/plans/2026-11-29-peer-events.md)
and [facade contract](../../../docs/plans/2026-11-29-node-peer-facade.md). A library built with `GOGO_WIDE_IDENTITY=1`
still starts each VM in compact mode: the owner must call
`gogo_set_wide_identity` once before loading, supplying nonzero PeerID,
PeerBoot and DomainBoot, and a DomainID (zero allowed). The host is
responsible for incarnation uniqueness. The values are copied, persist
through failed-load retries, and cannot be replaced. Existing gogo_config
and driver ABIs remain unchanged. Both boot and dynamic module loading
check the installed profile; a driver or mount with the capability name
cannot satisfy it. Wide VMs refuse the legacy node requirement.

The capability describes identity semantics only; authentication, session
admission and dispatch are the peer runtime's (`gogo-server`, which loads only
images with this requirement). `gogo-server --star` keeps the compact profile, and
the Go VM binding still exposes its compact configuration. See the
[representation and interface audit](../../../docs/plans/2026-11-29-peer-wide-identity-audit.md).

```sh
make BUILD=build/wide-values test-wide-values
make test-wide-values-san
make test-wide-hostnet
make test-wide-hostnet-san
make test-wide-host-api
make test-wide-host-api-san
make CC=clang test-wide-host-api-tsan
make test-wide-codec
make test-wide-codec-san
make FUZZ_SECONDS=20 fuzz-wide-codec
make test-wide-net test-wide-input
make test-wide-net-san test-wide-input-san
make test-wide-profile test-wide-profile-san
```

## VM lifetime binding

`vm.c` binds a fresh registry using `peer_vm_attach` before any codec call.
The codec rejects an unbound or mismatched registry. A `PeerVm` supplies the
core's optional `VmIdentity` policy; it must outlive the VM, registry and
storage, including shutdown/free callbacks. There is no detach API. A node
agent restart or session disconnect must keep this binding and all Ref
origins. Destroy it together with its VM; do not retain the registry after
the VM's allocation arena has been freed.

`actor_free` revokes exports before releasing the slot, after normal exit
notifications have run. This also covers failed-spawn cleanup. Revoking a
door permanently invalidates ActorID zero for that domain instance. Tests
cycle the actual VM slot through all 4096 generations (4095 for slot zero):
old wire ActorIDs and the dead door stay stale even when a local PID term
repeats. This protects wire identities; local compact PID aliases still
require 06-W. Watch/pending notification handling belongs to the dispatcher.

`heap_new_ref` checks the policy before heap allocation. Ref48's last serial
is usable; subsequent allocations return `R_SYSTEM_LIMIT` without advancing
the counter. MakeRef, both Call builtins, Monitor and SendAfter propagate
`actor.SystemLimit` (13, crash kind `system_limit`), not an OOM diagnosis.
OOM does not consume a serial. The unbound VM also stops permanently after
the last u64 serial, using `next_ref == 0` as its exhausted sentinel, never
allocating the zero Ref or reusing serial one.

The binding rejects an existing v1 distribution or identity policy, an
already-used registry, an overflowed local Ref namespace or mismatched slot
ranges. v1 node opens reject a bound VM, and its port cap cannot be changed
after binding. This adds one optional pointer to `Vm`, no per-Actor field,
and leaves the existing term/image representation intact. MCU-configured
host tests pass; actual cross-compiled size acceptance is still pending.

## Real VM values and transactional admission

`value.c` runs only on a VM owner. It supports integers, int64, negotiated
float32/64, strings, Bytes, byte/term slices, nil/zero values, reserved
structs, shaped own structs, and recursively nested full PID/Ref identities.
It reads actual Actor heaps/module constants and writes actual `Msg` blocks;
there is no intermediate object graph shared between workers. Source Bytes
handles become copied bytes, with no handle or allocator ownership crossing
VMs. Closures, buffers, mutable structs/maps and raw arrays are rejected.

Primitive tags follow v1's tag numbers in a separate codec. PID (`0x0b`) and
Ref (`0x0d`) each contain the complete 52-byte identity. Integer varints must
be canonical and fit their 32/64-bit width. Own structs use `0x12`, shape hash
u32, field count varint, name length/name, then fields. The older unshaped
`0x11` form is rejected; both modules must have matching shape metadata.
The compiler emits this metadata for programs importing `gogo/node` and for
every wide image (target host), so programs that use only
`gogo/peer` carry it too.

`PeerCodec.max_value_bytes` is supplied after deducting the operation's
fields, frame header and MAC; it cannot exceed 4096. Depth is limited to 16.
The receiver permits at most `2 * input_bytes + 64` heap words (plus a reply
header). This limits allocation amplification, including many empty slices.
Compact VMs support Ref48; the native wide codec supports Ref48 or Ref64 as a
primitive, but the dispatcher admits only wide-profile Ref64 routes.
A serial exceeding the negotiated width returns `PEER_CAPABILITY`, including
the explicit reply serial. A wide VM can still forward existing values after
exhausting its own Ref allocator. Width negotiation never truncates a Ref.

Compact admission uses a bounded `PeerTransaction` journal with at most 77 entries,
the maximum number of new 53-byte identity values in 4096 bytes. New
exports/proxies/origins are tentative owner-local state during the sizing
walk; nothing derived from them may escape before commit. Abort restores
slots, generations and counters exactly. There is no table-sized copy or
per-identity allocation. Normal mutators reject reentry while a transaction
is open (`PEER_BUSY`; the two count-returning cleanup APIs use `UINT32_MAX`).
Route/liveness callbacks and host callbacks must not yield, reenter the VM
or mutate this owner state.

Native wide codecs instead require `registry == NULL` and all three
`PeerValuePolicy` hooks: begin, identity, finish. The caller supplies an
owner-thread transaction checking authenticated READY/session, exact instance,
and export/import permissions, also for returning local and third-party PIDs.
`identity` stages permissions once per distinct kind/address; `finish(false)`
undoes them, `finish(true)` commits. A failing begin must undo its own work;
finish must not allocate or fail. Hooks cannot yield or mutate VM heaps or
entities. A VM-wide busy guard rejects recursive codec calls, even through
another `PeerCodec` instance. Before calling the codec, the dispatcher must
admit the operation and reserve signal/transport budget. Successful encoding
commits admission; it does not guarantee socket delivery.

The wide codec checks canonical identity data and complete local Actor
liveness before calling the policy. Ports and private compact PID/Ref values
are rejected; no remote proxy or Ref-origin table is allocated. Its at-most-77
entry checked-identity cache lasts only for that one value. It is not a
historical identity capacity limit. Ref bytes carry no routing or reply
authority. Standalone codec tests use a reversible counter and exact-domain
allowlist; `dispatch.c` supplies the messaging admission policy below.

Encoding validates/sizes first, then writes into the supplied output and
commits exports only on success. Receiving validates the whole value and
stages identities, allocates one message, decodes, and attempts a quota-aware
mailbox enqueue. Syntax/type/capacity errors, OOM and quota refusal release
the message and abort the transaction; the receiver is not killed. Failed
messages cannot consume permanent origin handles or retire proxy generations.
No partially decoded value is delivered. Once a valid message is admitted,
ordinary disconnect semantics apply; mailbox data is not rolled back.

`peer_value_receive` accepts a nonzero reply serial only as an internal
dispatcher input. It constructs an explicit reply block but does **not**
authenticate the reply or match a pending call. That must happen first in
the dispatcher, with caller, serial, remote instance and session checks.
Self-origin Ref values remain forbidden even inside a reply payload. The
compact codec requires the lifetime binding above and defensively refuses a
corrupt local Ref counter. The wide codec requires `wide_vm_init` and the
transaction policy. These hooks are exercised in real VMs by tests; `gogo-server`
installs the wide codec and dispatcher in every domain.

## Native-wide Actor dispatcher

`peer_dispatch_install` runs once after wide identity configuration/loading,
before Actor creation/start. Its bounded route, pending and watch tables and
per-slot full-incarnation export table belong to the VM allocator. A source
keeps a live VM waiting for external peer traffic; `peer_dispatch_stop`
fences every route, wakes outstanding calls and releases that keepalive.
Stopping is terminal. The host closes/fences the transports before stopping
the dispatcher. It never resets local identities or Ref counters.

The host supplies an owner-local `PeerTransport`. `ready` must verify the
exact authenticated peer, peer boot, session, connection incarnation and
announced domain instance. It is checked when installing a route and once
per admission (one encode or decode: the target route, then each other
route a PID of the body names); `publish` must verify the route again, so a
fence between the check and the publish still refuses the frame. The
dispatcher cannot authenticate a socket by itself. Route
tokens carry a non-wrapping local generation, so queued events from an old
connection cannot address its replacement. Frame domain IDs and boots are
checked again before accessing any Actor. The host must fence the transport,
run route cleanup and drain old queued events before acknowledging session
lease cleanup. Full domain-mux coordination remains work package 09.

The transport reserves one bounded frame before encoding or creating Call
state. Codec transactions stage local exports in a private signal journal;
only successful acceptance of the entire frame publishes those exports.
`publish` consumes its reservation on success and failure. If any bytes were
submitted, transport failure must poison the session; no retry or replay.
Callbacks cannot reenter the VM or synchronously deliver to another VM.
The TCP test adapter uses a fixed staging buffer and the reactor's bounded
write queue; production channel-credit reservation remains unfinished.

SEND payloads begin with 28 bytes: mode:u8 (0=Send, 1=Call), three zero bytes,
source ActorID:u64, target ActorID:u64, serial:u64, then one encoded body.
Ordinary Send has zero source and serial. Call has a nonzero serial and the
canonical caller ActorID (possibly door zero). The receiver constructs
`Request{From,Ref,Body}` in one private message block, with complete foreign
From/Ref identities. Wrapper and body validation, allocation, quota and
enqueue form one transaction. No partially built Request is visible.

REPLY payloads begin with caller ActorID:u64 and nonzero serial:u64, then
one body. Before decoding, the receiver matches the full caller incarnation,
pending serial and route generation; that route binds the full remote domain
instance and authenticated session. A different peer cannot answer another
peer's call. Delegating a Request to another Actor in the same remote domain
works; forwarding it to a different domain does not grant reply permission.
Ordinary self Ref payloads remain rejected even in an authorized Reply.

One bounded pending entry and a failure message are reserved/charged to the
caller before publishing a Call. A disconnected route can therefore enqueue
NoConnection with no allocation, even at the VM memory limit. Reply, timeout,
nonpositive timeout, actor exit and failed submission release the reservation.
Disconnect only fails calls on the affected route; a late Reply or terminal
callback cannot revive or fail calls in a new route incarnation. A Reply whose
Call already completed (it timed out, or the Reply is a duplicate) is dropped
as stale before decoding, counted (`peer_dispatch_late_replies`, `late_replies`
in `gogo-server --stats-ms`), and the session stays up. A Reply is treated as
forged and fails the session when its serial was never issued by this VM, or
when the addressed caller is still waiting on that serial but the Reply does
not match the pending Call's target Actor, route or route incarnation.

Published local Actor PIDs are transferable capabilities inside the
authenticated cluster, as with v1 exports. Encoding a local PID or publishing
a Call's From grants access; guessed or merely returned local PID bytes do
not. The door is public for Send/Call. Exports persist until the Actor is
released, including periods with no connections. Complete incarnation checks
prevent native slot reuse from reviving old exports. Third-party PIDs require
a ready direct route to the exact domain instance; there is no relay.

Native PID values contain domain/Actor identities, not a session ID. Reconnect
to the **same still-running domain instance** can route those identities again;
old pending Calls are never restored. A new peer/domain boot cannot resolve
the old PID. Compact proxy invalidation continues to use its separate rules.
Remote Monitor/Link/Unlink/Demonitor/Kill/GONE use the same exact route
incarnation and the control rules below. Multiple workers sharing a peer
connection still need the controller's domain/worker adapter and channel-credit layer.

### Remote Actor signals

`max_watches` bounds incoming/outgoing monitors and link edges together.
Every retained entry is charged to its local Actor. Outgoing monitors and
both directions of a link reserve a full wide DownMsg/ExitMsg at admission,
including the local monitor Ref and complete remote From. Inbound monitors
need only metadata: the remote watcher already holds its local failure
notice. A refused inbound watch gets Down/Exit NoConnection; it does not
terminate its target. Local watch-admission failure reports OutOfMemory.

LINK/UNLINK/EXIT/MONITOR/DEMONITOR/DOWN/KILL use a 32-byte payload:

| Offset | Bytes | Field |
|---|---:|---|
| 0 | 8 | source ActorID |
| 8 | 8 | target ActorID |
| 16 | 8 | relationship serial; zero for KILL |
| 24 | 4 | reason code; zero except EXIT/DOWN/KILL |
| 28 | 1 | serial origin: 1=source domain, 0=target domain |
| 29 | 3 | zero reserved bytes |

MONITOR/DEMONITOR use the watcher's Ref serial and origin=1; DOWN uses the
same serial and origin=0. Routes are always Ref64 (wide profile), so a
serial is never truncated.
DOWN is authorized by the exact local watcher incarnation, remote target,
serial and route generation. Demonitor removes local state before sending
its cancellation; a delayed DOWN is ignored and cannot recreate the watch.
Already enqueued DownMsg remains in the mailbox. Target exit sends newer
monitors first within its ordered route; there is no total order across
independent domains. Watcher exit cancels the remote inbound entry.

Each newly initiated LINK gets a separate non-reused u64 edge serial (it is
not a language Ref). Serial exhaustion refuses new links. LINK has origin=1;
UNLINK and EXIT identify which endpoint initiated the edge. Repeated Link
is idempotent. Crossed Link calls can temporarily retain one edge initiated
at each endpoint; Unlink cancels all locally known edges and terminal receipt
delivers one ExitMsg for the pair. Matching an old edge is required before
an EXIT has any effect, so Unlink/relink in the same session cannot be hit
by the previous edge's delayed EXIT. Concurrent operations at different
endpoints do not imply a global ordering guarantee.

A linked Normal exit is ignored by a non-trapping Actor and delivered to a
trapping one. Linked Killed remains trappable; a direct Kill(Killed) bypasses
TrapExit. All 32 reason bits are preserved; remote Reason.Func is empty.
KILL uses serial/origin zero and requires an exported non-door target.
LINK to the door produces NoProc and KILL cannot affect it. Monitoring the
door is allowed. These protections do not stop the door voluntarily initiating
its own outgoing relationships.

GONE contains only an 8-byte ActorID, asserted by that Actor's exact domain
instance/session. Sending to a dead target returns GONE to the sender. It
terminates matching Calls with NoConnection and watch/link relationships
with NoProc; it cannot affect another peer/domain or replacement incarnation.
No unbounded dead-remote-Actor tombstone table is retained: later sends still
let the owner check liveness. Refuse forged/unexported live targets separately.

Critical control frames must enter the ordered transport in full. On reserve,
readiness or publish failure, the mandatory transport `fail` callback fences
the exact connection. The dispatcher immediately clears all its routes for
that peer boot/session/connection, completing preallocated notices and Calls
without allocation. Other peers remain unaffected. The controller must also
deliver terminal events to other VMs sharing that connection. Failed sockets
cannot stay healthy while losing DOWN, EXIT, DEMONITOR or UNLINK. This path
never replays a signal on a new session.

The Actor exit hook sends its terminal/cancel controls before freeing its
watch metadata. The release hook also handles direct destruction and marks
the dying Actor exited before transport failure can wake it. No queued
notification may put a soon-to-be-freed Actor back on the run queue.

## Identity capacity and churn

`test_peer_churn.c` (`make test-peer-churn`, `-san`) drives every identity
table and counter to its documented limit and runs sustained churn.
`GOGO_PEER_CHURN_SCALE=N` multiplies the long loops; CI uses 1.

| Table / counter | Limit and behaviour at the limit (tested) |
|---|---|
| compact proxy table | 3072 slots with 1024 ports; 3073rd distinct import is `PEER_FULL` (no eviction); generations 1..4095 per slot, the last is usable once, then the slot retires; the whole table retired refuses forever and old terms stay `PEER_STALE` |
| compact export IDs | monotonic from 1, never reused after forget; table full is `PEER_FULL`; `UINT64_MAX-1` is the last ID, then `PEER_EXHAUSTED` permanently |
| compact Ref origins | 65535 handles, append-only for the VM lifetime (session down frees none); handle 65535 usable, next distinct origin `PEER_FULL` |
| wide ActorID | `incarnation << 16 \| slot`; strictly increasing per slot across real reuse; incarnation `2^48-1` is usable and exported, then the slot retires and the old ID gets GONE; with every free slot retired creation fails with `SystemLimit` |
| wide Ref64 serial | `2^64-2`, `2^64-1` usable for remote Monitor; then `SystemLimit` without wrapping; existing Refs still travel |
| dispatcher Link edge serial | `UINT64_MAX` is the last edge; later Links are refused, no wrap |
| dispatcher route generation | token `UINT64_MAX` valid; the slot then retires; all slots retired is `PEER_FULL` |

Sustained churn uses three wide VMs (A, B, C) with real dispatchers. Each
round B creates and publishes an Actor, its PID travels B→A→C, A and C send
to it, C monitors it, it exits (DOWN to C), and A's stale send gets GONE.
Every 64 rounds A↔B reconnect with a new session; every 256 rounds C is
destroyed and restarted as a new domain instance (new origin for A and B).
Checkpoints every 128 rounds alternate between "C just restarted" and "C
after 128 rounds". Each later checkpoint must equal the first checkpoint of
the same phase byte for byte: VM allocator bytes of A, B and C, and host
bytes of all three VMs. Every C instance must reach its teardown with the
first instance's exact byte counts and free all host memory. The measured
deviation is 0 B.

Measured memory per entry (macOS arm64; `sizeof` is the same on 64-bit Linux):

| Entry | Bytes | Lifetime |
|---|---:|---|
| compact proxy (per simultaneously imported remote Actor) | 80 | preallocated, 3072 max |
| compact Ref origin (per historical remote domain instance) | 48 | **never freed**; 65535 max = 3,145,680 B |
| compact export | 16 | preallocated |
| wide remote Actor / origin, outside live values | 0 (measured: receiving 1024 distinct remote PIDs and collecting them leaves VM and host bytes at or below the starting point) | no proxy, origin or tombstone table |
| wide PID or Ref value (from the [identity audit](../../../docs/plans/2026-11-29-peer-wide-identity-audit.md)) | 56 + 4 (array slot) | while the value is live in a heap |
| wide queued message carrying one remote PID | 72 | until received |
| dispatcher route slot | 152 | preallocated (`max_routes`) |
| dispatcher pending Call | 56 + charged reply header | preallocated (`max_calls`) |
| dispatcher watch (Monitor/Link edge) | 72 + charged notice | preallocated (`max_watches`) |
| per local Actor slot (export word + 48-bit incarnation) | 16 | VM lifetime |
| dispatcher base | 960 | VM lifetime |

A longer macOS arm64 run (`GOGO_PEER_CHURN_SCALE=1000`, 41 s, 7.5 MB max RSS)
completed 2,048,000 remote Actor lifecycles (14,336,000 frames, 32,000
session reconnects, 8,000 domain restarts) with A, B and C memory identical
to the first same-phase checkpoint at all 16,000 checkpoints (0 B deviation), 4,096,000 reuses of one Actor slot,
4,002 full compact proxy-table generations and 65,535 real origin imports.
The default CI scale takes well under a second.

The dispatcher sizes are measured as allocator deltas over 1024 entries and
equal `sizeof`. A wide server therefore has no count limit on remote Actors
or historical origins beyond live values and its configured route/call/watch
tables; compact mode keeps the 3072/65535 limits above.

## Verification

```sh
make BUILD=build/peer-runtime test-peer-c
GOTOOLCHAIN=go1.27.1 make BUILD=build/peer-runtime test-peer-value
make test-peer-san
tools/globals.sh --allow /dev/null runtime/dist/peer/protocol.c runtime/dist/peer/registry.c runtime/dist/peer/value.c runtime/dist/peer/vm.c
make BUILD=build/peer-runtime FUZZ_CC=clang-18 FUZZ_SECONDS=30 fuzz-peer
GOTOOLCHAIN=go1.27.1 make BUILD=build/peer-runtime FUZZ_CC=clang-18 FUZZ_SECONDS=30 fuzz-peer-value
python3 runtime/dist/peer/test/vectors.py
GOTOOLCHAIN=go1.27.1 make test-peer-dispatch test-peer-dispatch-san
GOTOOLCHAIN=go1.27.1 make CC=clang-18 test-peer-dispatch-tsan
```

The ten protocol/registry test groups cover identity vectors, HELLO/capabilities,
compact/wide profile vectors and every mismatch combination, frames,
header/length limits, A→B→C→A identity round trips, export/reconnect lifetimes,
capacity/generation retirement, compact Ref origin boundaries, and transaction
commit/abort/reentry/journal limits. Python
stdlib independently reproduces the embedded golden HELLO/session/MAC
vectors. The fuzz target round-trips accepted records byte-for-byte and
checks replay rejection. It includes a seeded corpus for HELLO, identities,
TLS-framed and HMAC-framed data; it does not exercise an actual TLS library.

Linux GCC normal and ASan/UBSan/LSan runs pass. Clang 18 libFuzzer completed
6,590,762 inputs in 31 seconds without a finding (coverage 174, feature count
322). This is a short parser fuzz run, not exhaustive proof. Source global
checks report no mutable globals or weak symbols. v1 host/MCU C tests and
worker integration regression continue to pass. The same targets pass on
macOS 15 (2026-11-30).

Ten additional real-VM test groups pass normally and under ASan/UBSan/LSan
(`detect_leaks=1`). They cover primitive and Bytes copying, compiled own
structs, nested PID A→B→C→A with GC and equality, Ref forwarding with different
local origin handles, self-Ref rejection, explicit reply blocks, every prefix
truncation of a nested value, trailing bytes, malformed varints/types/depth,
export/proxy/origin admission failure, cached-allocator quota and host OOM,
mailbox quota, unsupported/cyclic source values, automatic export/door
revocation across local generation wrap, Ref48 exhaustion and lifetime
binding/reconnect boundaries. Bytes remain readable
in the receiving VM after the source VM is freed. These tests exercise the
VM/heap/mailbox path directly, not real peer network connections.

The real-VM fuzz target creates and frees a tracked VM for every input. Any
rejected value must leave tables/counters/mailbox unchanged; accepted values
must survive receive, GC, re-encode and another decode/encode round trip.
Clang 18 completed 1,116,665 inputs in 31 seconds without a finding (coverage
599, feature count 1671). After adding lifetime binding, another 394,918
inputs in 11 seconds passed (coverage 605, feature count 1477). These short
runs do not replace final integration or long-running deployment validation.

Eight native wide codec groups pass normally and under ASan/UBSan/LSan.
They exercise full PID round trips and 4096 actual slot reuses, door expiry,
Ref64 exhaustion/forwarding and Ref48 limits, explicit replies, compiled own
structs/GC, rollback for truncation/trailing bytes/OOM/quota/permission errors,
cross-codec reentry, profile boundaries, compact interoperability and frame
budgets. Capacity tests import, retain across GC and re-encode 5000 PIDs and
65537 Ref origins without a compact registry. These are codec/heap tests,
not peer connection or throughput measurements. The dedicated wide fuzzer
tests both Ref widths, reply blocks and injected memory/quota failures;
390,931 inputs in 21 seconds passed (coverage 608, features 1706).

Five dispatcher unit groups cover full caller/Ref64 round trips, transferable
exports and unexported target refusal, 4096 actual slot reuses, reservation/
publish rollback, pending capacity, memory/quota failure, self-Ref reply
refusal, exact-session fencing and allocation-free disconnect completion.
Two Linux epoll/poll integration groups run compiled wide gogo programs in
three VMs over authenticated, fragmented loopback TCP: remote door/worker
Calls, returned PID equality, structured Send, positive/zero timeouts,
NoConnection after B disconnects, surviving A-C traffic and stopped dispatchers.
Normal, ASan/UBSan/LSan and Clang 18 TSan runs pass. This is not production
listener/domain-mux integration, automatic reconnect, mTLS or a load benchmark.

Ten additional remote signal groups cover monitor lifetime/order/cancellation,
full Ref64 beyond 48 bits and Ref48-route refusal, inbound quota/OOM, bounded watch capacity,
allocation-free disconnect, crossed links, same-session Unlink/relink races,
late-session controls, unready Unlink, direct-destruction cleanup, boxed reason
codes, TrapExit/Killed semantics, export/door protection, GONE and critical
control failure across multiple domains sharing a connection. The compiled
three-VM TCP tests now also exercise Monitor/Link/Kill, ordered cancellations,
NoProc/GONE, normal linked exit and bilateral disconnect behavior. The test
expects exactly one non-trapping linked worker on B to exit with NoConnection
when B is deliberately disconnected; unexpected crash reports still fail.
