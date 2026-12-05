# Peer channel flow control — implemented basic path

This implements the wire-credit part of work package 09. Actor frames remain
at-most-once: acceptance into host storage is neither mailbox admission nor
successful execution. Expanded fault, performance and stability gates remain
in the main plan.

## Wire contract

`PEER_CAP_CREDIT = 128` is offered and required by the worker server. Older
peers without this capability fail HELLO negotiation; there is no uncredited
fallback. The generic network/mux libraries can still operate without credit
when not connected to the worker adapter.

`PEER_CREDIT = 23` uses the normal authenticated/session-sequenced frame and
its exact source/target DomainID and nonzero DomainBoot. The session supplies
PeerID/PeerBoot. Both domains must already be announced and active. The payload
is exactly eight bytes:

| Offset | Size | Meaning |
|---|---|---|
| 0 | 1 | 1 = REQUEST, 2 = GRANT |
| 1 | 3 | Zero |
| 4 | 4 | Unit count, little-endian, 1..16 |

A REQUEST travels in the intended Actor-data direction; its GRANT reverses
the header domains. No request ID is needed: the authenticated ordered session
and exact domain instances identify the stream. A sender may have at most 16
unfulfilled requests plus unused grants per channel. A grant cannot exceed
its outstanding request count. A receiver rejects data without an unused,
already announced grant. Invalid credit state closes the exact peer session.
Stale domain instances are discarded by the mux before reaching credit state.

## Admission and ownership

1. A worker reserves its bounded process-TX buffer before encoding. Its owner
   alone accesses the VM, codec, Actor state and heap.
2. The I/O owner moves the immutable buffer into that channel's staging FIFO.
   The detached buffer remains charged to the original process-TX inbox.
3. Requests cover only frames already in that FIFO, up to the 16-unit window.
   There are no speculative idle grants.
4. Before granting a unit, the receiver reserves one real destination-worker
   inbox message. Payload capacity is `negotiated.max_frame - 40 - MAC`, where
   MAC is 16 bytes for HMAC and zero for TLS. Host message/record overhead is
   additionally charged. This reservation consumes both aggregate and channel
   item/byte budgets before any grant is transmitted.
5. A received Actor frame consumes a grant, fills that reserved host buffer
   and publishes it. Allocation is unnecessary at this publication point.
6. The VM owner takes, decodes and releases the buffer. Only actual release
   returns capacity; a wake prompts the I/O owner to service pending requests.

Local cross-VM traffic reserves the same RX inbox directly. Thus local frames,
remote grants, published remote frames and detached decode buffers all compete
against one real bounded destination budget. Advertising every peer an
independent full window cannot oversubscribe it.

RX storage pressure leaves a request pending. It does not close the session.
The normal nonblocking Send API still has a bounded sender queue: exceeding
that queue fences the peer connection and terminates affected Calls/watches.
This does not provide application-level backpressure or mailbox-space credit.

## Scheduling, bounds and control headroom

The host inbox and staged outgoing channels use frame round-robin, retaining
cursors across passes. Actor data and all Actor signals share each channel's
FIFO. Receiver grants rotate across demand slots, at most four allocations per
visited channel and 64 per pass. A channel awaiting grants does not block a
different channel on the same TCP connection.

Current fixed bounds:

| Resource | Limit |
|---|---|
| Worker RX / process TX inbox | 256 items, 2 MiB each; with I/O shards one TX inbox per shard, each with the full limit |
| Host channel within an inbox | 64 items, 256 KiB |
| Request + unused-grant window | 16 units per channel |
| Ingress demand descriptors | 256 per worker per I/O shard |
| Egress descriptors | 256 per I/O shard |
| Maximum complete wire frame | 4096 bytes |

Descriptors are preallocated but assigned only on demand. On 64-bit Linux,
they add 48 KiB per worker and 20 KiB for egress, per I/O shard, besides the
previously implemented inbox channel tables. Payload bytes remain in
existing budgets. With `--io-threads K` (scaling phase 3) each shard keeps
its own egress and ingress descriptors for the connections it owns; grants
from different shards to one destination inbox are not coordinated, and the
inbox's channel round-robin keeps them fair.

The worker server withholds one eighth of network TX item and byte capacity,
and one eighth of each connection's byte capacity, from Actor frames and
optional membership deltas. CREDIT, heartbeat and domain/connection controls
can use that headroom. This is bounded admission capacity, not a separate TCP
stream or a guarantee against unlimited control traffic.

`server_peer_network_try_send` reserves wire storage before assigning a
sequence. FULL/NOMEM/BUSY leaves the original staged frame and its credit
untouched. Once committed, no retry or replay is allowed. Wire-control ordering,
partial writes, TLS ownership and contiguous session sequences are unchanged.

## Lifecycle and observations

Demand, staged frames and grants bind an exact route token, local domain boot
and authenticated session. Domain/session retirement discards staged buffers
and cancels unconsumed grant reservations. Those reservations increment the
same worker pending counts as published frames, so cleanup ACK cannot precede
their release. Replacements start with zero credit; stale grants cannot fund
a new domain or session. Unrelated local pairs and peer channels keep running.

Existing queue statistics include reservation and detached-buffer occupancy.
`credit_requests`, `credit_grants` and `credit_received` count units;
`credit_waiting` counts staged frames lacking grants; `credit_buffers` counts
reserved unconsumed grants. These owner snapshots can lag current traffic.
`channel_rejected` includes storage-reservation refusals while credit requests
wait; a nonzero value does not by itself mean dropped Actor messages.

## Basic validation and remaining work

The native worker test pauses a destination, admits 48 ordered messages, then
queues 32 more plus a Call. It observes credit waiting while another domain
on the same session completes RPCs. Resuming the destination completes all 80
messages in order without reconnecting. Real HMAC and mTLS process tests also
complete the ordered batches and clean shutdown. Existing restart/watch and
queue-limit checks remain passing. Reactor tests verify data-limit refusal
while control reservation remains available and cancellation returns quota.

Demand-only grants add a request/grant round trip when a channel empties; a
sequential RPC can pay this in both directions. Maximum-sized reservations
also spend more storage on small frames. Window tuning, pooling, indexed
flow lookup, byte fairness and safe idle-credit retention need measurement
and remain performance work. Per-peer/process resource policy, graceful drain,
expanded malicious-peer/fault cases, long runs and physical multi-host tests
remain in work packages 10/11 and the unfinished lifecycle tasks of 08.
