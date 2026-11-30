# 06-W: compact/wide profile negotiation and identity capacity

Work package 06-W of the [peer runtime plan](2026-11-29-peer-runtime-plan.md#06-w--服务器宽-pidref-与强实例身份生产准入),
the two remaining items. Wire details are in the
[peer README](../../runtime/dist/peer/README.md#identity-profile-negotiation).

## Explicit profile negotiation and refusal

Before this change the wire had no way to say "my domains use wide
identities". A compact peer (Ref48, proxy/origin tables) and a wide peer
negotiated Ref48 whenever the wide side still offered it, and the wide
dispatcher accepted Ref48 routes; a compact peer met the `gogopeer` bridge
only through its separate Ref64 requirement, reported as a generic
capability failure. `gogopeer` also loaded compact images into wide VMs.

Decisions:

- Capability bit 11 (`PEER_CAP_WIDE`, 2048) is the wide identity profile.
  Absence is compact, so every existing compact HELLO and golden vector is
  unchanged. A wide HELLO must *require* bit 11 and Ref64; an optional or
  Ref48 wide claim is malformed (`PEER_PROFILE`). The profile is a property of
  the whole peer, not negotiated down: exactly one wide side is `PEER_PROFILE`
  on both ends, checked after cluster/PeerID/auth-mode and before generic
  capabilities. A new result code (appended to `PeerResult`) keeps the cause
  observable instead of folding it into `PEER_CAPABILITY`/`PEER_INVALID`.
- The HELLO version stays 2. An older binary that predates bit 11 sees an
  unknown required bit and fails with `PEER_CAPABILITY`, so no old peer can
  silently accept a wide one.
- Admission is enforced at every layer that could see a mismatched session:
  `peer_wire_init` (wide must be Ref64), `peer_dispatch_route_up` (wide + Ref64
  only, `PEER_PROFILE` otherwise), the compact `PeerCodec` (refuses bit 11),
  and `peer_session_init*` (inconsistent local claim). The dispatcher's
  Ref48 branches became unreachable and were removed. The wide codec itself
  still supports Ref48 as a tested primitive; it is not a production entry.
- `gogopeer`/the bridge offers and requires bit 11 + Ref64, and in-process
  routes carry bit 11. `server_runtime_new` in the wide build refuses an
  image without the `wide_identity` requirement (`SERVER_INVALID`); the CLI
  prints the reason before starting any domain.
- MCU/v1: no change to `runtime/vm`, the v1 protocol or MCU builds. `make
  vmsize` reports the same 34423-byte linked core as the base commit.

| Test | Coverage |
|---|---|
| `test_peer` group `profiles` | Python-reproduced wide HELLO/session vectors; compact↔wide in both roles/orders; compact offering/requiring Ref64; three malformed wide claims via write/read/negotiate and wire-level bit flips; version/magic first; missing required and unknown optional/required bits between wide peers; cluster/conflict/auth precedence |
| `test_peer_session` group `profiles` | HMAC and TLS backends: wide↔wide ACTIVE with Ref64; 3 compact variants × 2 roles fail both ends with `PEER_PROFILE`, no AUTH/READY, no lease claim, dial reservation released; inconsistent local wide HELLO refused at init |
| `test_peer_network` group `profile_mismatch` (epoll/kqueue and portable poll) | real TCP: wide dialer vs compact acceptor and the reverse; the acceptor's new `profile_rejected` counter records `PEER_PROFILE` (the dialer only sees the close); an inconsistent wide HELLO from a wrong cluster is not counted as a profile refusal; no authentication/up; same nodes connect once profiles match |
| `test_peer_dispatch` / `test_peer_signals` | Ref48, non-wide, Ref48-only, bad width routes refused (`PEER_PROFILE`), no frame sent; Ref64 serial beyond 2^48 travels untruncated |
| `test_peer_value` | compact codec refuses bit 11 on encode and receive without mailbox mutation |
| `test_peer_worker` | compact image refused by `server_runtime_new`; full peer worker suite still negotiates the wide profile |

## Remote Actor/origin churn, counter boundaries and capacity

New `runtime/dist/peer/test/test_peer_churn.c` (`make test-peer-churn`,
`test-peer-churn-san`, in `make test` and CI). It is white-box: it includes
`dispatch.c` to set route generations and read the private table sizes.
`GOGO_PEER_CHURN_SCALE=N` lengthens the loops; the default is short.

Groups:

1. Compact tables at the real limits: the 3072-slot proxy table filled,
   refused without eviction, churned through whole session generations and
   finally retired at generation 4095; export IDs monotonic, never reused,
   `UINT64_MAX-1` last then exhausted; 65535 append-only Ref origins
   (real imports at scale ≥ 16, seeded otherwise) with session-down freeing none.
2. Wide ActorIDs: real reuse of one slot (4096 × scale), strictly increasing
   incarnations, stale IDs answered with GONE; incarnation `2^48-1` usable and
   exported, then the slot retires; every free slot retired makes creation
   fail with `SystemLimit` instead of wrapping.
3. Wide counters: Ref64 `2^64-2`/`2^64-1` used by remote Monitors, then
   `SystemLimit`; an existing Ref still travels; the last Link edge serial;
   route token `UINT64_MAX`, slot retirement and `PEER_FULL`.
4. Sustained churn over three wide VMs: per round an Actor is created on B,
   its PID passes B→A→C, both send to it, C monitors it, it exits (DOWN), A's
   stale send gets GONE. A↔B reconnect every 64 rounds; C restarts as a new
   domain instance every 256 rounds. Each checkpoint must equal the first
   checkpoint of its phase (C fresh / C after 128 rounds) exactly, for the VM
   bytes of A, B and C and host bytes of all three; each C instance ends with
   the first instance's bytes and frees all. Measured deviation: 0 B.
5. Memory per entry, measured as allocator deltas (see the README table):
   compact proxy 80 B, compact origin 48 B (never freed, 3,145,680 B at the
   limit), compact export 16 B; wide: 0 B retained per remote Actor or
   origin (asserted: VM and host bytes after receiving and collecting 1024
   distinct remote PIDs are not above the start), 72 B per queued message carrying one remote PID, route 152 B,
   pending Call 56 B, watch 72 B, 16 B per local Actor slot, base 960 B.

Long run (macOS arm64, `GOGO_PEER_CHURN_SCALE=1000`): 41.0 s, 7.5 MB max
RSS; 2,048,000 remote Actor lifecycles, 14,336,000 frames, 32,000 reconnects,
8,000 domain restarts, A/B/C memory identical per phase at all 16,000
checkpoints; 4,096,000 slot
reuses; 4,002 proxy-table generations; 65,535 real origin imports (2.2 s).

These are in-process dispatcher/registry tests with an in-memory transport;
socket throughput, multi-host behaviour and the 24-hour mixed load remain
work package 11.
