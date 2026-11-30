# Peer discovery implementation

This extends work package 08, retaining the full architecture and acceptance
scope in [the runtime design](2026-11-29-peer-runtime-design.md#6-服务器对等网络).
Static mTLS is committed in `46c19a3`. The pure membership core below is
implemented and tested; membership discovery is not yet available in the
server. This document records the implementation sequence and the boundaries
that its tests enforce.

## Milestones

1. **Implemented: member records, bounded candidate state and transactional snapshots.**
   Pure host C; no sockets, VM pointers or route callbacks. Record codecs,
   digest/pagination, owner revisions, expiry, conflict observations and
   assembly deadlines. Tests include missing/reordered pages, partial/full
   rejection, poisoned relay revisions and exact-instance LEAVE.
2. **In progress: TLS seed channels and dynamic controller integration.** The
   opt-in TLS transport now supports unknown/pinned seed identities and
   separate discovery ALPN/handler checks (see [TLS boundary](2026-11-29-peer-tls.md#discovery-transport-boundary-implemented-internal-api)). Multi-seed
   join/bootstrap, explicit candidate admission/address policy, bounded
   discovery connections and dial budgets, incremental updates and periodic
   anti-entropy. Seed control channels must work in either PeerID ordering;
   canonical Actor sessions remain lower-ID dialed and single per peer.
   Candidate/peer slots may only be reclaimed after exact session and worker
   cleanup; slot generations never rewind and Ref origins are unaffected.
3. **Pending: runnable discovery and acceptance.** Expose joining/joined/bootstrap
   status, never report join success before a seed authenticates and a full
   snapshot commits. Test multiple seeds, a cold three-process mesh, seed
   loss, partitions/recovery, stale summaries, address/name/identity conflicts,
   8–64 peers and resource pressure. Linux/macOS and performance evidence
   remain distinct.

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
Header kinds are SUMMARY, REQUEST, PAGE, DELTA and SELF. Fields include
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
| 4 | 1 | SUMMARY=1, REQUEST=2, PAGE=3, DELTA=4, SELF=5 |
| 5 | 1 | Version 1 |
| 6 | 2 | Record count, 0–7 |
| 8 | 8 | Publisher epoch, nonzero and never wrapping within its boot |
| 16 | 2 | First record / next requested cursor |
| 18 | 2 | Total records, 0–512 |
| 20 | 12 | Reserved zero |
| 32 | 32 | SHA-256 content digest |

SUMMARY/REQUEST have no records; SUMMARY has cursor zero. PAGE contains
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
  are unchanged; MEMBERS is not advertised by the network controller yet.
- `tools/globals.sh --allow /dev/null runtime/dist/peer/members.c` with
  `GLOBALS_CFLAGS=-std=c99`: no mutable globals or weak symbols. The core
  has no threads; controller thread testing remains part of integration.

`make test` now includes these core tests. Linux/macOS CI includes memory
checks, and Linux CI includes bounded fuzzing; macOS has not run locally.
Reproduce vectors/corpus with `python3 runtime/dist/peer/test/members_vectors.py`
or `--corpus DIR`; run the complete fuzz target with
`GOTOOLCHAIN=go1.27.1 make FUZZ_SECONDS=45 fuzz-peer-members`.
Local logs: `/tmp/gogo-peer-members-{final,compat,fuzz,fuzz-target}.log`.

## Controller work still required

The existing immutable `peer[]` array also sizes the mux, bridge and TLS
connection cap. Discovery therefore needs a configured peer capacity,
stable dynamic slots, and auditable generation retirement across all three
layers; simply appending learned addresses is insufficient.

A seed is a regular server, not an Actor relay or identity issuer. The
TLS discovery transport now has its own ALPN; its future application handler
must admit membership control only. It can authenticate a seed whose PeerID
is not known before dialing, then learns that identity from its certificate. It never weakens
the pinned-identity requirement of normal Actor TLS connections. Explicit
discovery mode grants cluster-CA membership; the default static mode keeps
its configured allowlist. The server host does not yet enable this internal
transport option. Candidate address ranges, connection/dial quotas
and join deadlines must be configured and enforced before enabling this.

Experimental HMAC remains an explicit static mode. Runtime discovery
initially requires individual TLS identities; no shared-token claim is
silently treated as a certificate. Domain/service name APIs and placement
remain work package 10; the membership core only provides conflict-aware
metadata lookup and cannot create a route.
