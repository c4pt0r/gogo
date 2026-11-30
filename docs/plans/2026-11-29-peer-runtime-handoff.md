# Fixed-shard peer runtime: development handoff

The current milestone implements Actor factories with key/load/affinity placement.
Development stops after committing this milestone and filing the English handoff
issue, at the user's request. The full peer runtime objective remains unfinished.

## Architecture to preserve

- Fixed VM shards are the long-term architecture. One worker owns each VM,
  including its Actors, heaps, mailboxes, ports and codec. Actor ownership does
  not migrate during its lifetime; `actor.Spawn` stays in the current domain.
- I/O ownership is separate. Cross-thread work uses bounded host buffers and
  full incarnation tokens; background threads must not access a VM heap.
- Server processes connect directly as peers. One peer connection multiplexes
  domains instead of creating a worker-by-worker socket mesh.
- Wide server identity and compact MCU/v1 remain separate profiles and entry
  points. Preserve fail-close, OOM fail-stop, ordering and no implicit replay.
- Complete basic functional tests before expanding fault, stability and
  performance coverage. Commit at reviewable milestones.

## Implemented baseline

Work packages 00–05 have a Linux baseline: per-VM hostnet state, measurements,
bounded inboxes, reactor separation and fixed VM workers. Native wide identity,
compiler/image/C embedding support and the local multi-process peer path exist.

The server now has mutual TLS, seed discovery and member synchronization,
heartbeats, domain multiplexing, direct in-memory transport, channel fairness and
credits, transport drain/owner LEAVE, qualified domain names, advisory Ready,
paged status, bounded public service directories, the wide `node` facade and
exact-instance event subscriptions. The event milestone is `df84d3c`.

The factory milestone adds `peer.StartFactory`, `ChooseFactory`, `Create`,
`InspectFactory` and `LocalLoad`. Factories register local entry functions,
create linked local Actors, enforce bounded child capacity and preserve exact
factory PIDs. Placement uses stable rendezvous hashing, queued-Actor load then
child utilization, and soft/hard affinity. Creation is attempted once;
`Creation.Uncertain` identifies a failed Call whose effects are unknown.

## Remaining implementation, in suggested order

1. **Unified resource budgets (work package 10).** Account for process, peer,
   domain, inbox, codec, TLS/network and future blocking-pool resources. Reserve
   before allocation/admission, retain charges through detached/in-flight buffers,
   and return them on every completion/rejection/teardown path. Keep terminal
   control progress possible under pressure and expose actionable refusal reasons.
   Acceptance: configuration limits and metrics match actual ownership; ordinary
   creation/RPC/stop flows respect them without leaks or unbounded waiting.
2. **Bounded blocking pool (10).** Adapt a representative blocking operation with
   copied/owned inputs and outputs, bounded workers and queue capacity. Completion
   returns to the owning worker with full incarnation checks. Specify cancellation,
   deadline, late completion and shutdown semantics. Never move an existing
   synchronous callback to a thread while it still accesses VM memory.
   Acceptance: one blocked operation does not stall another VM's timer/I/O, and
   stopped/restarted domains cannot receive an old completion.
3. **Application lifecycle (10).** Add business admission stop, readiness withdrawal,
   bounded application drain, ordered service shutdown and controlled rebuild on
   top of the existing transport drain. Define factory/supervisor ownership and
   audit cancellation of Actors that trap exit signals. Document application
   idempotency/reconciliation for unknown execution results. Preserve stale PID
   failure and avoid implicit replay. Factory force-kill is not graceful drain.
4. **Candidate and duplicate-identity diagnostics (08).** Complete observable
   owner revisions, candidates, duplicate PeerID/boot/name conflicts, pending
   handshake/dial state and dial budget decisions. Existing name conflict handling,
   address admission and bounded discovery are only part of this item. Candidate
   metadata or a third-party report must not evict a healthy authenticated session.

## Deferred validation and optimization gates

- **06-W:** finish explicit compact/wide capability negotiation and rejection
  verification; large remote-Actor/origin churn, counter boundaries and memory
  accounting/capacity acceptance. Existing narrow codec/identity tests are not a
  substitute for sustained server-scale validation.
- **04/05/07/09:** actual macOS/kqueue and multi-physical-host validation. Cover
  direct A–C traffic independent of B/seed, same-process versus network semantics,
  isolated domain restart and exact old-instance rejection.
- **11 compatibility:** full v1 regression, MCU builds/image-size gates and host
  single-worker fallback. Keep the old test targets and protocols intact.
- **11 performance:** 1/2/4/8/16 workers, I/O/reactor configurations, local/remote
  hosts, TLS, closed-loop throughput and fixed-arrival-rate mixed workloads.
  Record throughput, latency tails, failures/timeouts, per-thread CPU, scheduling
  and inbox delays, wakeups, copying/allocation costs, RSS and queue watermarks.
- **Known performance gap:** the recorded direct/reactor comparison was roughly
  99k versus 35k operations/s. This remains an unresolved optimization item, not
  evidence of a performance improvement. Demand-driven wire credit also adds RTT
  cost; measure before changing its ownership or reservation rules. Factory probes
  are serial and load sampling scans the run queue; profile before optimizing.
- **11 fault/stability:** sanitizer and race checks over the final integrated
  paths; wrong credentials/cluster, half-handshake, partitions/blackholes, reconnect
  storms, queue saturation, OOM, stale callbacks, late completions and shutdown
  races. Then run the planned 24-hour mixed load with peer/domain churn and slow
  consumers. Check bounded memory, progress and exactly one terminal completion.
- **11 capacity/profile review:** proxy/origin/ActorID/channel and kernel socket
  buffer accounting. Optimize hash indexes, batching, buffer pools and partial
  write offsets only when measurements justify them. Evaluate the original
  8-worker/5x CPU-throughput target on suitable independent workloads.
- Update supported API/configuration/error/metric/migration documentation and
  publish the actual tested environment and limits. Do not describe basic tests
  or short microbenchmarks as production readiness.

## Evidence for this milestone

On Linux with `GOTOOLCHAIN=go1.27.1`:

- `make test-peer-worker`: 16 groups passed, including factory key distribution,
  queue-hotspot observation and avoidance, affinity, Ready/capacity admission,
  child cleanup, factory replacement, domain restart and stale choices.
- `make test-peer-server test-peer-server-tls`: process regressions passed,
  including HMAC/mTLS factory scenarios; the TLS discovery fixture's 2 groups passed.
- `make test-server-workers`: 7 compact worker groups and 2 process/CLI tests passed.
- `go test ./compiler ./cmd/gogo` passed.
- Host v1 Star/NoNetwork/NodeHello and MCU-configured Star/NoNetwork passed.
- The `examples/peer_factory` wide image ran in two real VM domains, placed
  8 keyed jobs across both domains, completed their RPCs and shut down cleanly.

These checks are basic functional/compatibility evidence. Extended failure and
stability coverage for the new factory code remains explicitly deferred.

## References

- [Full work-package plan](2026-11-29-peer-runtime-plan.md)
- [Architecture and original acceptance requirements](2026-11-29-peer-runtime-design.md)
- [Factory API and implementation limits](2026-11-29-peer-factory.md)
- [Peer server operations](../../runtime/server/PEER_SERVER.md)
- [Runnable factory example](../../examples/peer_factory/main.gg)

Out of scope remains shared-VM work stealing, transparent Actor migration,
global singleton/state replication, transparent MCU v1/peer identity bridging,
arbitrary multi-hop routing, automatic replay and exactly-once execution.
Sparse meshes, multiple lanes and shared immutable large buffers require their
own evidence and scope decisions; they are not implicit completion requirements.
