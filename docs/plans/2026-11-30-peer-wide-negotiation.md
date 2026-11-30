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
| `test_peer_network` group `profile_mismatch` (epoll/kqueue and portable poll) | real TCP: wide dialer vs compact acceptor and the reverse; `rejected` increments on both sides, no authentication/up; same nodes connect once profiles match |
| `test_peer_dispatch` / `test_peer_signals` | Ref48, non-wide, Ref48-only, bad width routes refused (`PEER_PROFILE`), no frame sent; Ref64 serial beyond 2^48 travels untruncated |
| `test_peer_value` | compact codec refuses bit 11 on encode and receive without mailbox mutation |
| `test_peer_worker` | compact image refused by `server_runtime_new`; full peer worker suite still negotiates the wide profile |
