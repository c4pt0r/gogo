# Peer identity and candidate diagnostics (08)

Work package 08 item: observable owner revisions, candidates, duplicate
PeerID/boot/name conflicts, pending handshake/dial state and dial budget
decisions. Operator documentation is in
[PEER_SERVER.md](../../runtime/server/PEER_SERVER.md#identity-and-candidate-diagnostics).

## Contract

- Diagnostics only observe. Every hook sits after the existing admission,
  dial or rejection decision; the dial order and cursor, lease checks and
  rejection results are unchanged. No metadata, rival connection or
  third-party report can evict, fence or replace a healthy session.
- The network I/O owner keeps fixed tables: one candidate per peer slot,
  configured seeds, the existing member table (owner revision, verified,
  connected, left, TTL), one pending entry per connection slot, 16 rival
  observations and 32 aggregated decisions. Member `boot` conflicts are
  derived when read (two verified live boots of one PeerID); the worker
  bridge derives `name` conflicts from authenticated announcements.
- Rival classification: `suspect` when a connection claims an active or
  claimed PeerID; `concurrent` when the active session answers a heartbeat
  probe sent after the rival appeared; `ended` when the active session ends
  without that proof; `replaced` when a different boot becomes active;
  `same-boot` when the rival claims the active boot. HMAC rival boots are
  unauthenticated HELLO claims; mTLS rivals are certificate-authenticated
  but rejected before HELLO, so their boot is unknown.
- Decisions are aggregated by PeerID/decision/reason/result/role/IP and
  logged only on a candidate's state transition (every allowed dial is an
  event). Periodic peer-slot refusals refresh the existing entry only.
  Full tables replace the least recently seen entry.
- Thread boundary: the bridge I/O thread fills a staging array and swaps it
  with the published view under the bridge mutex when the network's
  diagnostic version or the name table changes, and at least once a second.
  Readers copy one entry per call (`server_runtime_peer_diag_next`, the
  `diag/N` port command behind `peer.Diagnostics`). Times are absolute
  CLOCK_MONOTONIC milliseconds; readers compute ages.

## Cost

`ServerPeerDiag` is 208 bytes. The bridge preallocates two buffers of
`3*P + max-pending + seeds + 2*M + 48` entries (P = peer capacity, M = member
capacity): about 230 KiB for discovery defaults, 0.86 MiB at the maximum.
The network adds 16 rivals, 32 decisions and small per-slot fields. A
refresh walks O(P + M + connections) entries and O(P^2) name comparisons;
it runs only on change or once a second. The dial pass now scans all
candidates to record deferrals instead of stopping at the budget.

## Evidence (macOS, 2026-11-30)

- `make test-peer-network`: 15 groups (4 new): concurrent HMAC rival with
  both boots while the session keeps carrying data; 40 distinct rivals keep
  16 entries and report drops; a rival that is never proven, then ended and
  replaced by a new boot; one pending slot defers the second static
  candidate (`pending-full`) and the first dial's handshake deadline and
  timeout outcome are visible.
- `make test-peer-worker`: name conflict diagnostics with both parties, in C
  and through `peer.Diagnostics` in the gogo client.
- `TestPeerWorkersIdentity` (HMAC and mTLS): two processes with one PeerID
  (separate state directories) are classified `concurrent` while A keeps
  one authenticated session; a SIGSTOPped process is fenced by heartbeat
  and its same-PeerID successor is classified `replaced`; with discovery a
  seed reports a live boot conflict, relays the second boot to an observer,
  and the observer's session and pinned owner record stay intact.

## Review fixes

- A rival seen while the lease is only CLAIMED records the claimant's HELLO
  boot as first party and cannot be proven by a later PONG; a rival that
  itself activates reads as `replaced`, never as its own duplicate. Test:
  a genuine PSK holder completes HELLO/AUTH and freezes after the acceptor's
  READY; the real peer's dial is the rival and later takes over.
- HMAC rivals (unauthenticated HELLO) become `unverified`, not `concurrent`
  (`conflicts_unverified`), use at most half of the rival table, never evict
  authenticated entries, and evict one-shot claims first. A recurring rival
  survives a 40-HELLO flood; mTLS rivals reach `concurrent`
  (`test-peer-tls-network`).
- The bridge builds the snapshot without its mutex (stage, network and name
  table are I/O-thread-owned) and locks only to swap buffers.

Not done: extended fault/stability, physical multi-host and performance
validation remain under 08/11. There is no book chapter for peer status yet.
