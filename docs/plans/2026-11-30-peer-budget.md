# Peer runtime: unified resource budgets (WP10 item 1)

Scope: the fixed-shard `gogopeer` / `gogopeer-tls` host runtime. Implements
design §8.3/§8.4/§9.1/§10: every host buffer layer is accounted, reserved
before allocation and released after free, under a process cap, with control
headroom. v1 `gogoserver`, `gogovm` and MCU code paths are unchanged (they
create no budget node).

## Settled policy (unchanged)

- Phase 1 stays fail-close: an ordinary Send never blocks; a frame that cannot
  be queued fences the whole peer session (or local domain pair), now with a
  recorded reason. RX pressure pauses reads. No `Busy` admission API yet.
- Capacities are configured independently, and the process node bounds their
  sum. Defaults equal the previous compile-time constants with an unlimited
  process cap, so behaviour only changes when configured.

## Model

`runtime/server/budget.h`: a node has byte/item limits and control headroom.
`reserve(node, class, bytes, items)` charges the node and all ancestors or
nothing; DATA may not use any level's headroom, CONTROL may. A refusal is
counted on exactly one node (own-limit refusals are attributed by the owner
with `server_budget_refused`) and the tree keeps the last refusal (node,
class, bytes, serial).

Locking choice: per-level CAS with rollback instead of one tree mutex. Every
inbox reservation would otherwise serialize all workers and the I/O owner on
a process-wide lock; the atomic version costs one CAS per level and may be
called under the inbox/reactor lock. The trade-off: a concurrent rollback can
refuse a reservation within one frame of a limit; nothing ever exceeds a
limit (checked by an 8-thread TSan test that samples every node). Membership,
enumeration and the refusal record use one leaf mutex (creation/refusal/stats
only).

Tree in the peer runtime:

```text
process            cap = process-bytes (default unlimited), control = process-control-bytes
├── domain.<id>.rx DATA     worker RX inbox, incl. receiver credit reservations
├── bridge.tx      DATA     process TX inbox (worker -> I/O owner)
├── net.rx         per frame: Actor frames (SEND..KILL) DATA, others CONTROL,
│                           classified by the type byte before reservation;
│                           1/8 of net.rx is control headroom
├── net.tx         DATA for Actor frames (reserve_data), CONTROL for the rest
├── tls            CONTROL  tls-connection-bytes per session, admission to free
├── discovery      CONTROL  member storage per discovery exchange
└── (blocking)     extension point: a pool adds its child via
                   server_runtime_budget() + server_budget_new()
```

With `--io-threads K` above 1 (scaling phase 3), `bridge.tx`, `net.rx`,
`net.tx` and `tls` become parents with the configured totals, and each I/O
shard gets its own child with the full limits (`bridge.tx.0`, `net.rx.0`,
`net.tx.0`, `tls.0`, ...): one hot shard can still absorb a burst of the
size one I/O thread could, while the parent bounds the sum. `discovery`
stays one node (shard 0 runs discovery; an inbound discovery exchange
accepted on another shard charges it too).

Inbox and reactor nodes are created and freed by their owner (an inbox node
lives until the last inbox reference, so detached buffers that outlive
`server_inbox_free` stay charged). Each component keeps its own equivalent
local limit; its node mirrors that limit, so the node's limit *is* the
enforced limit. Freeing a node that still holds a charge aborts: every
teardown path in the tests doubles as a leak check.

Actor signals (Monitor/Link/Exit/Down) are DATA: they share the per-channel
FIFO with messages and cannot be prioritized without reordering. Control
progress under data pressure relies on: preallocated terminal flags (no
budget), transport control headroom (`net.tx` 1/8, per connection 1/8, process
`process-control-bytes`), per-frame network RX classes, and credit grants
that are retried rather than failing.

Codec: Actor encoding reserves a full frame (header + max capacity) before
encoding, so codec scratch is charged; decoding reads the charged RX buffer.
VM tables (pending Calls, watches) are VM heap under `--memory-mb`;
`max-calls`/`max-watches` are now configurable. `total-bytes` optionally
checks `process-bytes + sum(domain memory)`.

## Configuration and observability

`ServerBudgetConfig` (`server_runtime_defaults` fills it) with
`server_budget_config_set/format/check` and `server_runtime_budget_check`
(names the offending key). `gogopeer --limit KEY=VALUE` (repeatable) and
`--print-limits`. Network TX limits of the peer runtime now come from this
config instead of `ServerRuntimeConfig.reactor` (v1 keeps using the latter).

`--stats-ms`: one `server budget node=...` line per node (used, peak, limit,
control, items, refusals by class), `server budget_refusal ...`, queue line
`queue_rejected/budget_rejected/fenced_full`, I/O line
`tx_held_bytes/tx_connection_peak/tx_refused_connection/tx_refused_shared`.
APIs: `server_runtime_budget_next`, `server_runtime_budget_refusal`,
`server_runtime_budget`, `server_inbox_budget`.

## Tests

- `test_server_budget`: limits, control headroom per level, refusal
  attribution, leak abort, config parse/format round trip and validation,
  8 threads x 20000 reserve/release with a concurrent observer (TSan).
- `test_server_inbox` `budget_accounting`: node usage equals the accounting
  allocator's live message bytes; detached buffers keep the node alive after
  `server_inbox_free`; OOM rollback; ancestor vs own refusals.
- `test_server_reactor` `process_budget`: DATA stops at process headroom,
  CONTROL uses it, a refused write ends the connection with `SERVER_END_FULL`,
  teardown to zero.
- `test_peer_worker` `budget_ownership_test`: 14 non-default keys reach the
  enforcing queues (node limits); children sum to the process node and bridge
  nodes equal the inboxes' bytes at quiescent points of RPC traffic; every
  node is zero after stop/join (and free aborts otherwise).
- `test_peer_worker` `budget_pressure_test`: `process-bytes=160k` makes a
  flood fail at the process node (`budget_rejected`, `fenced_full`, last
  refusal `process/data`) before any channel limit, while domain/I/O probes,
  heartbeats (no timeouts) and an unrelated peer's RPC continue.
- Go `TestPeerWorkersLimits`: `--limit` round trip through `--print-limits`,
  named validation errors, `total-bytes`, configured limits in `--stats-ms`,
  clean shutdown. `TestPeerWorkersTLSBudgetRefusal`: TLS admission refused by
  the cap reports `budget_refusal node=process class=control`; the pair runs
  check one session charged to `tls` (TLS) or no `tls` node (HMAC).

## Review fixes (2026-11-30)

1. net.rx was CONTROL as a whole, so an inbound Actor flood could take the
   process control reserve; a refused CONTROL write (PONG, session output)
   then ended that connection with `SERVER_END_FULL` and new TLS sessions got
   `PEER_FULL`. The reactor now optionally reads one body byte before
   reserving (`ServerReactorConfig.rx_data`) and reserves with
   `server_message_reserve_class`; net.rx is DATA by default with 1/8
   control headroom. Tests: reactor `rx_classes`, peer worker
   `budget_inbound_test` (inbound flood into a blocked domain plus an
   outbound flood under `process-bytes=160k`: no control refusal, no
   heartbeat timeout, an unrelated peer keeps completing RPCs).
2. With TLS and a finite cap, startup requires the control reserve to hold
   one `tls-connection-bytes` session plus two frames (field names both keys).
   Go `TestPeerWorkersTLSBudgetRefusal` checks the startup error and, with room
   for exactly one session, that a second peer's session is refused as
   `process/control` while the first stays up.
3. `total-bytes` rejects domains with `mem_limit == 0` (no VM cap).
4. `max-calls`/`max-watches` tables (`peer_dispatch_table_bytes`) must fit in
   half of each domain's memory; documented as VM tables, not host buffers.
5. `fenced_full` counts only routes actually fenced; allocation failures are
   `fenced_nomem`.

## Not done / limits

- OpenSSL's real buffers are estimated by `tls-connection-bytes`; kernel
  socket buffers are not counted. The default process cap is unlimited.
- No per-peer node: a peer's usage is its connection TX limit and the
  `tx_connection_peak` / `tx_refused_connection` counters, not a full
  per-peer report. lib/peer status pages do not show budgets yet.
- Actors on a budget-ended session see the same NoConnection/Down as before; the node
  that refused is visible through stats/refusal counters, not per Actor.
- No blocking pool node is created here; the extension point is documented.
