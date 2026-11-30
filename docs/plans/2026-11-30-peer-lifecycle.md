# Peer runtime: application lifecycle (WP10 item 3)

Scope: the fixed-shard `gogopeer` / `gogopeer-tls` runtime. Adds business
admission stop, readiness withdrawal, a bounded and staged application drain,
ordered shutdown in front of the existing transport drain/owner LEAVE
([shutdown record](2026-11-29-peer-shutdown.md)), and controlled domain
rebuild. v1 `gogoserver`, the wire protocol and MCU paths are unchanged.

## State machine

Per domain boot (`ServerDomainStats.lifecycle`, CLI `lifecycle=`):

```text
running -> draining -> flushing  -> stopped      (domain drain / rebuild)
                    \-> quiesced -> stopped      (process stop)
```

- **draining** (StopAccepting + Quiescing): under the bridge mutex the
  endpoint sets `app_draining`, forces `business_ready=false`, emits a local
  `DomainChanged` (with `Draining`), and wakes the I/O owner, which announces
  Ready=false to peers through the existing DOMAIN_STATUS path. `ready/1`,
  new participants (`drain-join`) and factory `Create` are refused with
  `Closed`. Joined participants are notified stage by stage (0..3): stage n
  only after every lower-stage participant acknowledged or closed.
- **flushing** (domain drain, DrainOrFail): all participants done or the
  deadline passed; the VM keeps running until this endpoint's reserved/queued
  remote sends (`tx_pending`) and unconsumed local sends are gone, so a reply
  sent just before the acknowledgement is not lost with the old boot. Then the
  worker stops the VM (WorkersStopped) and detaches; the I/O owner announces
  DOMAIN_DOWN.
- **quiesced** (process stop): the domain finished its application phase but
  keeps running with the transport open. When every domain is quiesced or
  terminal, whichever thread observes it calls the old stop path:
  `server_peer_bridge_stop` freezes source instances and closes send
  admission, then `stopping` lets workers stop VMs, then the I/O owner drains
  and sends LEAVE (ReactorsStopped), then join/free (Free). This keeps the
  design §8.4 order and reuses the frozen-boot transport flush.
- One absolute monotonic deadline per drain (`app-drain-ms`, default 5000,
  1..600000; `server_domain_drain` may pass its own). Repeated requests can
  only shorten it. At the deadline the VM is torn down regardless.

When `server_runtime_stop` finds no joined participant in any domain it
freezes the transport immediately, exactly as before; every existing test
and an application that never calls `WatchDrain` keep the previous timing.

## Application API (`gogo/peer`)

- `WatchDrain(stage) (actor.PID, error)`: a small observer Actor holds a peer
  port registered as a participant; it monitors the caller and sends
  `peer.Drain{Watch, Stage, Deadline}` when due. One outstanding native read,
  answered by the VM owner's port scan (`drains_notify`), no polling timer.
- `DrainDone(watch)`: acknowledges (`drain-ack`); Busy before notification.
  Closing the port (observer exit, caller exit) counts as acknowledged.
- `Draining()`, `DomainStatus.Draining` (local domains only).
- Factories: `FactoryOptions.Drain`/`DrainStage` (opt-in, see review fix 2); a joined factory joins at start, refuses
  `Create` with `Closed` (also when `LocalLoad` already reports draining,
  before its own notification), `ChooseFactory` skips draining targets, and
  it acknowledges when its last direct child exited. `Creation.Uncertain` is
  false for that refusal.

Factory/supervisor ownership: the factory owns its direct linked children and
nothing else; descendants and external effects stay application-owned. A
forced `actor.Kill(factory, actor.Killed)` is not a drain.

## Trap-exit audit

Teardown at the deadline is `vm_stop`/free on the owner thread, not an exit
signal, so `TrapExit(true)` does not exempt an Actor; no Actor code runs. A
CPU-bound Actor is preempted by the step budget and the worker re-checks the
deadline every loop (the idle poll is bounded by the deadline). Only a native
host callback that never returns can delay it, as already documented for the
transport deadline. Remote watchers see the usual `NoConnection` Down/Exit.
Tested: an Actor that traps exits survives `actor.Kill(p, actor.Shutdown)`,
plus a busy loop and a participant that never acknowledges, all end at the
deadline for both a domain drain and a process stop.

## Rebuild

`server_domain_drain` then `server_runtime_restart`, or `SIGHUP` in the CLI
(running domains one at a time, `server rebuild domain=N old_boot=B boot=B+1`).
A new boot starts with no Ready, participants, names, services, factories or
subscriptions; old PIDs fail; nothing is replayed. Restart is refused while a
process stop is draining.

## Idempotency and reconciliation

Documented in [PEER_SERVER.md](../../runtime/server/PEER_SERVER.md#unknown-results-idempotency-and-reconciliation):
caller-chosen idempotency keys recorded with the effect, reconcile by key
before retrying `Creation.Uncertain`/Call timeouts/NoConnection, never treat a
new boot as the old instance, durable keys across rebuilds, fencing for
single-owner effects.

## Tests

- `test_peer_worker` `lifecycle_test`: two processes; a remote client holds an
  in-flight Call and a factory child; `server_domain_drain` (STALE for another
  boot, deadline not extendable). The client observes Ready withdrawn
  (subscribed after Ready), new work refused (`Closed`), `ChooseFactory`
  Closed, `Create` Closed with `Uncertain=false`, `WaitReady` Busy, the
  in-flight reply, then Down. Stage 0 (main) waits for the reply, stage 1
  (factory) for its child; the domain ends `stopped` without timeout, the
  other domain stays running. After restart the old worker PID and door fail,
  the new door has boot 2 and the new boot executed nothing (no replay).
  All budget nodes return to zero.
- `lifecycle_deadline_test`: a stuck participant, a trap-exit Actor that
  survived Shutdown and a busy Actor; domain drain of 300 ms times out with
  `drain_pending=1`; after rebuild, a process stop with `app-drain-ms=700`:
  repeated stop keeps the deadline, restart is refused, the peer sees Ready
  withdrawn before the LEAVE's Down (event order) and no LEAVE before the
  deadline, the transport drain completes, budgets are zero.
- `test_peer_host`: `app-drain-ms` defaults, range and duplicates.
- Go `TestPeerWorkersLifecycleSigterm` (HMAC and mTLS): SIGTERM with an
  in-flight Call; client sees withdrawal, refusal, the reply, then Down;
  final line `app_drain=1 app_drain_timeout=0 app_drain_pending=0`,
  `drain_done=1`, peer LEAVE received.
- Go `TestPeerWorkersLifecycleRebuild` (HMAC and mTLS): SIGHUP rebuild of both
  domains with the same client checks as `lifecycle_test`.

## Verification

macOS 15 (Apple clang, Go from the repo toolchain):

- `make test` passed.
- `make test-peer-worker` (23 groups), `-san` (ASan/UBSan) and
  `CC=clang make test-peer-worker-tsan`: all groups passed.
- `make test-peer-host` / `-san`, `make test-server-workers`,
  `make test-peer-server`, `make test-peer-server-tls`, `-san`,
  `CC=clang ... -tsan`: passed. The full Go peer suite also passed 3/3
  repeated runs; one earlier unrepeated run of `TestPeerWorkersProcesses`
  (unchanged test, machine shared with other builds) failed once on a
  missing final domain line and did not recur in 15 isolated runs.

Linux workstation (`GOTOOLCHAIN=go1.27.1`, gcc and clang, LSan active):

- `make test-peer-worker test-peer-host test-peer-server test-peer-server-tls`
  passed (23 worker groups).
- `make test-peer-worker-san`, `test-peer-host-san`,
  `test-peer-server-tls-san`, `CC=clang make test-peer-worker-tsan`,
  `CC=clang make test-peer-server-tls-tsan`: passed.
- `make test-server-workers test-server`: passed.

No VM or MCU source changed (`make vmsize` not applicable).

## Review fixes (2026-11-30)

1. Rebuilt workers inherited the CLI controller's unblocked SIGINT/SIGTERM/
   SIGHUP. `server_thread_create` (inbox_posix.c) now blocks every
   asynchronous signal around `pthread_create` for workers, the peer I/O
   owner and the v1 reactor. Test `signal_mask_test`: after a drain and
   rebuild, a process SIGUSR1 stays pending while the controller blocks it
   and is then handled on the controller (fails without the fix).
2. Factory participation is opt-in (`FactoryOptions.Drain`); a default
   factory never delays a drain. `lifecycle_test` adds a non-participating
   factory with a never-ending child; the drain still finishes without a
   timeout.
3. Documented: children of a participating factory must watch at a stage no
   higher than the factory's (not validated: the runtime does not know which
   participant belongs to which factory).
4. `drains_notify` returns on an owner-only flag set by the owner's
   `drain_begin`, so owners do not scan ports or take the bridge mutex
   before their boot drains.
5. SIGHUP waits (bounded by `app-drain-ms`) for each rebuilt boot to run and
   be Ready before draining the next; otherwise it stops and reports
   `rebuild_failed reason=not-ready|ended`.
6. The stopped boot is reported once; a failed restart reports
   `rebuild_failed reason=restart` and makes the exit status 1. Go tests:
   rebuild order (domain 2 drains after domain 1 is Ready), single report,
   and `TestPeerWorkersLifecycleRebuildStall` (exit status 1).

After the review fixes and the merge of main (blocking pool, resolve port;
pool threads now also start with signals blocked, and each incarnation's pool
client is closed on every stop path including drain/rebuild), on macOS and
on Linux: `make test`, `test-peer-worker` (26 groups) / `-san` / `-tsan`,
`test-server-workers`, `test-workers-san` / `-tsan`, `test-server-blocking`
/ `-san` / `-tsan`, `test-peer-server`, `test-peer-server-tls` / `-san` /
`-tsan`, `test-peer-host` / `-san` all passed. On Linux, three rounds of
`taskset -c 0,1 make test-peer-worker` and `taskset -c 0,1 make
test-peer-server test-peer-server-tls` passed.

## CI fix: final report lost on stop (2026-11-30)

macOS CI `TestPeerWorkersNode/tls` (and one earlier local
`TestPeerWorkersProcesses` run): a server exited 0 but its stderr ended in
the middle of a stats block, with no stopped domain lines or drain line.
Cause: the CLI's SIGINT/SIGTERM/SIGHUP handler was installed without
`SA_RESTART`. With a slow log reader the controller blocks writing stats to
a full stderr pipe; the stop signal makes that `write` fail with EINTR, and
stdio keeps the stream's error flag. macOS libc then fails every later
`fprintf(stderr)` without writing (a standalone C/Go reproduction confirms
it); glibc keeps writing, which is why Linux never showed it. Fix: install
the handler with `SA_RESTART` and `clearerr` stdio before each report. The
regression test `TestPeerWorkersStopWhileStderrBlocked` (part of
`test-peer-server`) stops a server with `--stats-ms 1` while its stderr pipe
is unread; on macOS it fails without the fix (exit 0, report missing) and
passes with it. Verified on macOS and Linux: `make test`,
`test-peer-server`, `test-peer-server-tls` / `-san` / `-tsan`,
`test-peer-tls-network`, `test-server-workers`, `test-workers-san` /
`-tsan`; Linux also `taskset -c 0,1 make test-peer-server
test-peer-server-tls` three times. Parallel stress copies on macOS showed no
missing report; their only failures were listener port collisions between
copies (`runtime setup failed`), a harness artifact of running copies in
parallel.

## Not done / limits

- No wire flag for draining: remote peers see Ready=false only.
- The runtime does not reject application traffic during a drain; handlers
  refuse new work (the test app replies `Closed`).
- In a process stop, quiesced domains keep running until all domains are
  done; per-domain stop order inside a process is not configurable.
- No operator API beyond SIGHUP (all running domains) and the C calls; no
  per-domain CLI selector or remote admin command.
- Factory drain is opt-in and waits for direct children only; no built-in
  drain signal is forwarded to children, and child stages are not validated.
- Extended fault/stability coverage (drain under partitions, overload,
  OOM during drain, long runs) remains with work package 11.
