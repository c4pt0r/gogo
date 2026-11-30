# Peer discovery implementation

This extends work package 08, retaining the full architecture and acceptance
scope in [the runtime design](2026-11-29-peer-runtime-design.md#6-服务器对等网络).
Static mTLS is committed in `46c19a3`. The pure membership core below is
implemented and tested. The server now supports explicit join/bootstrap,
periodic seed synchronization and dynamic direct Actor sessions. This document
separates working discovery/gossip from pending lifecycle and fault/stability work.

## Milestones

1. **Implemented: member records, bounded candidate state and transactional snapshots.**
   Pure host C; no sockets, VM pointers or route callbacks. Record codecs,
   digest/pagination, owner revisions, expiry, conflict observations and
   assembly deadlines. Tests include missing/reordered pages, partial/full
   rejection, poisoned relay revisions and exact-instance LEAVE.
2. **Implemented: TLS seed exchange and dynamic controller.** Unknown/pinned
   seed identities use isolated discovery ALPN. Both roles exchange SELF;
   the dialer pulls paged snapshots and ACKs the atomic commit. Multi-seed
   join/bootstrap, explicit CIDRs, bounded discovery storage/pending dials,
   stable dynamic peer slots and periodic seed pulls are connected to the
   existing I/O owner, domain mux and fixed VM workers. Direct Actor sessions
   send authenticated owner SELF and pin the exact live instance.
3. **Implemented: basic runnable discovery.** CLI stats distinguish
   joining/joined/bootstrap, direct peers and temporary discovery connections.
   A join succeeds only after a full seed snapshot commits. Linux basic tests
   cover paged TLS exchange with an incremental update in both identity
   orders, and three processes/two domains each with periodic discovery of
   a later leaf, multiple seeds and direct leaf-to-leaf Actor Call/Reply.
4. **Implemented: incremental dissemination and learned-peer anti-entropy.**
   Changed records propagate as paced DELTA batches; TTL-only refreshes do not
   broadcast. Round-robin learned contacts share the bounded seed exchange pool.
   A four-process chain of seed addresses converges to a direct mesh with
   leaf-to-leaf Actor calls, observed DELTAs and learned-endpoint snapshots.
5. **Pending functional work:** owner LEAVE broadcast (with bounded shutdown
   drain), explicit name/identity conflict diagnostics and service-name APIs.
6. **Deferred validation:** seed loss, partitions/recovery, stale summaries,
   address/name/identity conflicts, 8–64 peers and resource pressure. Per the
   current development priority, complete basic functions first and expand
   fault/stability tests afterward. macOS, physical multi-host and performance
   evidence remain distinct.

## Candidate data model

Each record identifies one `(PeerID, PeerBoot)`. Revision orders changes
only within that exact boot; it never chooses a winner between boots.
Records contain up to four canonical numeric IPv4 endpoints, a bounded peer
name, advertised protocol capabilities and domain hints (DomainID/DomainBoot).
At most 32 domain hints fit in one record, with an explicit total count so
truncation cannot imply a complete catalog. Actual DOMAIN_UP/DOWN on a
verified direct session remains the sole authority for business routes.

The table has an explicit capacity of at most 512 candidate instances and
at most two boots per PeerID. Caller-provided storage and equally bounded
scratch storage support atomic batch merges. Third-party candidates do not
mark a peer verified or connected. An owner record is verified only when
its exact PeerID/PeerBoot matches authenticated source information supplied
by the controller. The controller separately pins a verified, active direct
instance so gossip expiry cannot remove it.

A relayed revision, even UINT64_MAX, cannot override verified owner metadata.
A fresh owner statement can replace an unverified claim regardless of that
claim's revision. Older verified revisions are ignored; equal verified
revisions with differing content are conflicts, not last-writer-wins.
Different boots can coexist as candidates. Two verified, live instances
with one PeerID or two connected instances with one name report conflict;
neither causes the table to close a socket or select a winner.

TTL uses receiver monotonic time, is capped, and does not participate in
the content digest. Repeated relayed versions do not renew expiry. Owner
refreshes can renew their own record. A disconnected, expired candidate can
be reclaimed; live pins cannot. An authenticated owner can displace an
unverified candidate when capacity is full, but cannot displace a verified
entry or live pin. Two retained verified boots block a third until expiry.
This is discovery metadata, not Actor/Ref storage or failure consensus.

The core LEAVE operation accepts only the exact authenticated owner instance,
with a non-stale revision. A live pin returns BUSY until the controller has
fenced and unpinned that session; the metadata operation never closes it.
A local tombstone suppresses relayed reintroduction
until TTL expiry. Tombstones and third-party failure observations are not
relayed as authoritative LEAVE. The network adapter still has to fence the
matching session and wait for worker cleanup before reusing it.

## Wire and snapshot contract

The MEMBERS payload has an explicit 64-byte header and fixed 512-byte
records, encoded field by field. A full 4096-byte peer frame carries at most
seven records; the sender also respects the negotiated frame maximum.
Header kinds are SUMMARY, REQUEST, PAGE, DELTA, SELF and ACK. Fields include
publisher epoch, cursor/count/total and a SHA-256 content digest. Reserved
bytes and unused record slots must be zero. Records are sorted by PeerID
then opaque boot bytes for hashing, never to order liveness.

The sender freezes a bounded snapshot while paging. The receiver explicitly
starts an expected summary, requests the next cursor and accepts contiguous
pages for that exact epoch/digest/total. It validates the complete sorted
view and digest before any merge. Missing, reordered, repeated, changed or
timed-out pages discard the tentative view. A failed merge leaves the
published table unchanged; a short snapshot never deletes another peer's
records merely because they are absent.

Snapshot capture sweeps local expiry and advances the publisher epoch if
records disappear, so one epoch cannot describe two different contents.
Paging subtracts sender residence time; if any frozen record expires the
sender must restart the snapshot. The receiver applies its local TTL cap
before subtracting assembly time at commit. This intentionally undercounts
lifetime for later pages, rather than extending it. Empty views
are explicit. DELTA is a complete, digest-checked bounded batch; a full
queue may drop a delta and rely on periodic anti-entropy, but must expose
that loss and never pretend the snapshot was applied.

### Exact payload layout

Integers are unsigned little-endian. Identity and digest bytes are opaque.
`members.h` exposes logical structs; no C struct layout is serialized.

| Header offset | Bytes | Meaning |
|---|---:|---|
| 0 | 4 | `GGM1` magic |
| 4 | 1 | SUMMARY=1, REQUEST=2, PAGE=3, DELTA=4, SELF=5, ACK=6 |
| 5 | 1 | Version 1 |
| 6 | 2 | Record count, 0–7 |
| 8 | 8 | Publisher epoch, nonzero and never wrapping within its boot |
| 16 | 2 | First record / next requested cursor |
| 18 | 2 | Total records, 0–512 |
| 20 | 12 | Reserved zero |
| 32 | 32 | SHA-256 content digest |

SUMMARY/REQUEST/ACK have no records; SUMMARY has cursor zero. ACK has
cursor=total and echoes the committed snapshot epoch/digest/total. PAGE contains
contiguous records within total; only an empty view permits a zero-count
page. DELTA has cursor zero and total=count>0; SELF has cursor zero and
total=count=1. The digest is SHA-256 of ASCII `gogo-peer-members-v1` followed
by each sorted canonical record, with its TTL field zeroed. DELTA/SELF check
that digest immediately; PAGE checks it after full assembly. The digest
detects mixed content; it is not authentication. Transport authenticates the
publisher and supplies exact source identity separately.

| Record offset | Bytes | Meaning |
|---|---:|---|
| 0 | 16 | PeerID, nonzero |
| 16 | 16 | PeerBoot, nonzero |
| 32 | 8 | Owner revision, nonzero; UINT64_MAX is terminal, never wraps |
| 40 | 8 | Capabilities; identity and one Ref width required |
| 48 | 1 | Reserved zero |
| 49 | 1 | IPv4 endpoint count, 1–4 |
| 50 | 1 | Domain hint count, 0–32 |
| 51 | 1 | Name byte length, 0–31 |
| 52 | 32 | ASCII name, zero padded; alphanumeric first, then alphanumeric/`_`/`-`/`.` |
| 84 | 32 | Four 8-byte endpoint slots: IP4, port:u16, reserved zero:u16 |
| 116 | 4 | Remaining TTL milliseconds, 1–600000 |
| 120 | 2 | Total advertised domains, hint count–256 |
| 122 | 6 | Reserved zero |
| 128 | 384 | 32 slots of DomainID:u32 + nonzero DomainBoot:u64 |

Endpoints sort by IP bytes then port and may not repeat. Domain hints sort
by DomainID and may not repeat. Empty slots and unused name bytes are zero;
readers reject noncanonical padding, embedded name NULs, truncation and
trailing bytes without changing output. An unknown optional capability is
retained as metadata; existing HELLO negotiation remains authoritative.

### Storage and owner contract

The controller supplies two entry arrays for atomic merge and distinct
arrays for frozen outbound snapshots and inbound assembly. All operations
run on one I/O owner. No function allocates, uses a clock, starts a thread,
touches a VM or calls a route/socket callback. The maximum is 512 entries
per table and two boots per PeerID. Smaller configured capacities are
supported and quota failures leave the published table unchanged.

On Linux amd64 in this build, a record is 624 bytes and an entry is 640.
At maximum capacity, table+scratch consume 655360 bytes; one snapshot and
one receiver require 319488 bytes each, about 1.23 MiB combined before
small control structs and bounded stack batches. Each additional concurrent
snapshot/receiver has its own cost. Controller integration must budget that
concurrency explicitly; it must not allocate maximum-size assembly per
possible connection. Merge/lookups are bounded linear scans and snapshot
sorting is allocation-free heapsort; optimization remains profile driven.

The receiver is scoped to one authenticated publisher instance/channel.
It remembers the last successfully committed epoch and digest, rejects
older epochs and differing content for that epoch, and never advances this
marker on timeout or failed merge. Reinitialization on a new PeerBoot is
required; boots are never ordered. Capacity rejection does not imply that
an otherwise healthy Actor session should be disconnected.

### Linux validation of the core

- `GOTOOLCHAIN=go1.27.1 make test-peer-members`: 12 groups pass, including
  strict record/packet parsing, independent SHA-256 vectors, poisoning and
  owner recovery, atomic quota/conflict rollback, TTL/pins/tombstones,
  duplicate boot/name conflicts, snapshot paging and epoch changes,
  receiver rejection/replay/expiry, counter/clock limits, and a 512-record
  transfer over 74 pages. No partial view is published.
- `make test-peer-members-san`: the same 12 groups pass under ASan/UBSan
  with leak detection. Clang static analysis emits no diagnostics.
- The seeded parser/assembly fuzzer completed 2,971,703 inputs in 46 seconds
  without a finding (coverage 937, features 3927). It checks canonical
  re-encoding, failed-parser output preservation, atomic merge/commit and
  owner pin/LEAVE boundaries. This is a short fuzz run, not soak acceptance.
- `make test-peer-c test-peer-session`: protocol/registry 9, session 8 and
  TCP/reactor 2 backend groups pass. Existing caps and session wire format
  were unchanged at that core milestone. The controller now negotiates
  the MEMBERS capability (bit 6) in explicit discovery mode only.
- `tools/globals.sh --allow /dev/null runtime/dist/peer/members.c` with
  `GLOBALS_CFLAGS=-std=c99`: no mutable globals or weak symbols. The core
  has no threads; controller thread testing remains part of integration.

`make test` now includes these core tests. Linux/macOS CI includes memory
checks, and Linux CI includes bounded fuzzing; macOS has not run locally.
Reproduce vectors/corpus with `python3 runtime/dist/peer/test/members_vectors.py`
or `--corpus DIR`; run the complete fuzz target with
`GOTOOLCHAIN=go1.27.1 make FUZZ_SECONDS=45 fuzz-peer-members`.
Local logs: `/tmp/gogo-peer-members-{final,compat,fuzz,fuzz-target}.log`.

## Controller integration

The immutable config sets peer capacity (default 64, max 256) independently
of optional static candidates. Mux, bridge and TLS pool use that capacity.
A dynamic slot is reclaimed only after no live candidate, outbound attempt,
active lease or retained endpoint references it, and worker/buffer cleanup
is complete. Lease generation and dial serial survive reuse by another
PeerID. Learned records never directly announce a domain or create a route.

One owner-local table holds `min(2 * max-peers + 1, 512)` instances. It has
one equally bounded scratch array. Each active discovery exchange allocates
one record array of that capacity, either frozen send or receive assembly,
up to `max-discovery` (default min(4, max-pending), maximum 32). Closing
exchanges remain charged until their retained buffers retire. TLS connections
share the `max-peers + max-pending` hard pool; discovery creates at most one
outbound attempt per owner pass, ordinary Actor dials at most eight. Configured
seeds retain per-contact backoff; learned endpoints are also polled, rotating
through the dynamic slots, at most once per ceil(discovery-ms / 3) ms.
Configured seed endpoints are not duplicated as learned contacts. Closing
learned-peer exchanges keep their dynamic slot from being reused.

Each discovery exchange has an absolute handshake-ms deadline after TLS
verification; connect and TLS have their existing deadlines. The client
waits for the server's close after queuing ACK, avoiding lost buffered ACKs.
The server closes only after an exact ACK proves the full snapshot was
committed. A committed client retains join evidence even if ACK/close fails.
Temporary discovery sessions never claim an Actor lease or invoke worker
up/down callbacks. The first SELF must match the channel certificate's
PeerID and fixes its PeerBoot for that exchange.

Every advertised candidate address must match explicit configured CIDRs,
as must accepted source addresses. Dynamic mode admits the cluster CA's
individual TLS identities, while static mode keeps its configured allowlist.
HMAC remains static-only. A seed is any discovery-enabled server, not an
Actor relay or identity issuer. See [operator configuration](../../runtime/server/PEER_SERVER.md#automatic-discovery).

Direct Actor sessions require MEMBERS support in dynamic mode and exchange
SELF after HELLO/READY. Verified exact instances are pinned until session
fencing. Admission/table pressure rejects metadata without closing a healthy
Actor session. No third-party down/expiry instruction fences a direct peer.
Names and domain hints remain metadata; current SELF advertises one configured
endpoint, immutable name and no domain hints. DOMAIN_UP/DOWN remains authoritative.

Basic Linux checks for this milestone:

- `make test-peer-discovery`: two real TLS groups, both PeerID orderings,
  two-page snapshot, owner DELTA during transfer, atomic commit and ACK.
- `make test-peer-server-discovery`: periodic single-seed and multiple-seed
  cases, three processes with two domains each, no static peer lists,
  later-node discovery and bidirectional leaf Actor PID/integer Call/Reply.
- `make test-peer-server-tls`: all five top-level Go tests pass, including
  the new discovery cases and existing TLS/HMAC process/provisioning/CLI tests.
- Existing `test-peer-members` 12, `test-peer-network` 9,
  `test-peer-tls-network` 4 and `test-peer-mux` 27 groups pass.

These runs used `GOTOOLCHAIN=go1.27.1`. No new discovery sanitizer/fuzz/soak
campaign is claimed. Expanded fault/stability acceptance stays pending.


### Incremental dissemination milestone

Each table slot keeps a content digest (TTL excluded) and a monotonic local
change serial. Each peer slot keeps a bounded vector of accepted serials,
cleared on a new direct session. This avoids rebroadcasting expiry refreshes,
tracks record-slot reuse without aliasing old versions, and needs no queue
of historical member changes. The extra storage is `40*M + 8*P*M` bytes on
this build, where `P=max-peers` and `M=min(2*P+1,512)`: at most 1,069,056
bytes. It is allocated before startup, not per incoming discovery request.

The owner emits at most three DELTA batches per gossip tick, rotating among
active sessions. Tick spacing is clamp(discovery-ms/20, 10, 250) ms. Batches
hold up to seven records, respect negotiated frame size, and subtract local
residence time from unpinned TTLs. Content from an exact owner is not echoed
back to that same instance. Successful enqueue advances only that peer's
accepted serials; this is not a delivery acknowledgment.

The reactor now exposes reserve/commit/cancel. Reserve refusal leaves the
connection healthy, and charges both global and per-connection budgets on
success. Gossip reserves before calling the sequence-changing encoder, so
refusal cannot create a sequence gap. Commit retains fail-closed transport
semantics; accepted frames are never replayed. The existing business write
API is unchanged. A refused delta remains eligible at a later paced tick;
periodic complete snapshots provide anti-entropy independently of deltas.

SELF ordering is recorded after identity validation, even if metadata
admission fails. Otherwise a subsequent valid DELTA could incorrectly fence
a healthy Actor session merely because its earlier SELF met a full table.
Successful SELF admission still pins only the exact verified instance.

Basic checks: the reactor's two owned-backend cases exercise charged reserve,
non-fencing quota refusal, cancel and commit through actual socket delivery;
all 15 existing reactor groups pass. `TestPeerWorkersDiscovery/gossip` starts
four processes (two VM domains each) with seed edges A→B←C←D. All converge
to three direct peers and the outer leaves perform PID/integer Calls. B has
no configured seed and must report a completed learned-peer snapshot plus
sent/received DELTAs. Existing discovery cases also pass. Expanded fault and
stability campaigns remain deferred.
