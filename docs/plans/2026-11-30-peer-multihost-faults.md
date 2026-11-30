# Peer runtime: multi-host validation and fault injection (WP11 04/05/07/09, 11 fault)

Scope: the fixed-shard `gogopeer` / `gogopeer-tls` server profile. This
record covers real two-machine validation (macOS/kqueue and Linux/epoll on
one LAN) and fault injection between processes in Linux network namespaces.
It is functional and stability evidence, not a performance or production
readiness claim. The planned 24-hour mixed load has not been run.

## Tools

| What | Where | Gate |
|---|---|---|
| Scenario functions over explicit hosts | `tests/dist/peer_multihost_test.go` | — |
| One-machine variants (CI) | `TestPeerWorkersSemantics`, `TestPeerWorkersDomainRestart` in `make test-peer-server[-tls]` | none |
| Two machines | `TestPeerMultiHost`, `make test-peer-multihost` | `GOGO_PEER_REMOTE`, `GOGO_PEER_REMOTE_ADDR`, `GOGO_PEER_REMOTE_BUILD`, `GOGO_PEER_LOCAL_ADDR` |
| Namespace fault injection | `tests/dist/peer_netns_test.go` (`TestPeerNetns`) via `tools/peer-netns-faults.sh` | `GOGO_PEER_NETNS=1`, root, Linux |
| Test program modes | `runtime/server/test/progs/peer/faults.gg` (`semantics`, `domain-restart-client`, `fault-client`, `faultWorker`) | — |
| Single-domain rebuild from the CLI | `gogopeer --rebuild-on-usr1 ID` (new; SIGUSR1 runs main's SIGHUP rebuild machine for one domain) | — |

The remote host runs processes through `ssh` (BatchMode). Each process is
started as `echo $$ > pidfile; exec gogopeer ...`, so signals go to the exact
remote PID by name (`kill -USR1`, never a number: SIGUSR1 is 30 on macOS and
SIGPWR on Linux). Every scenario gets fresh directories on both hosts;
leftover remote processes are killed and directories removed on cleanup.

`faultWorker` echoes Calls (optionally after a delay), and requires the
one-way Sends of its client to arrive strictly increasing: gaps are allowed
(at-most-once after a fenced session), a replay or reordering panics the
worker. `fault-client` alternates `burst` padded Sends, one Send and one Call;
it requires every reply to equal its own Call's sequence number, at most one
Down per Monitor (and exactly one, with reason NoConnection, within 15 s of a
NoConnection Call), and no other message in its mailbox (a late Reply leaking
into the mailbox would fail it). It re-resolves the door after a fence and
prints `fault progress|done ok= noconn= timeout= other= downs= resolve_errors=
sessions=`. After traffic stops the tests require every budget node to return
to zero (only live TLS sessions may stay charged to `tls`/`process`).

## Part 1: two physical hosts

Environment: Mac Studio (Apple M3 Ultra, 32 cores, macOS 15.7.9, Apple clang
17, OpenSSL 3.6 from Homebrew, kqueue) at 192.168.1.16 and a workstation (AMD
Ryzen 9 9950X, 32 threads, Ubuntu 24.04.3, Linux 6.17, gcc 13.3, OpenSSL
3.0.13, epoll) at 192.168.1.96. Both on the same Wi-Fi LAN (ICMP RTT 4.5–10.6
ms, avg 6.3 ms). The LAN was used, not Tailscale; the macOS application
firewall was disabled and the workstation INPUT chain accepted the ports.
Both hosts built the same tree; Go 1.27.1.

Scenarios (each in HMAC and mTLS unless noted; "local" = Mac):

| Scenario | Placements | Checks |
|---|---|---|
| mesh | A,B local/C remote; A local/B,C remote; and both mirrored | B SIGKILLed then SIGTERMed and restarted with its persistent ID while A holds a Call/Monitor/Link on it: pending Call fails NoConnection, exactly one Down and one Exit (NoConnection), old worker PID and old door rejected, fresh door differs; C keeps probing A directly while B is down (≥ 3 successful probes during the outage, never "target gone"); one connection per peer; clean drain on SIGTERM |
| semantics | client local→server remote and reverse | identical transcripts against an in-process domain and a remote domain: string/PID/struct replies, Send, Send order (50), Call timeout, late Reply dropped with no Down/leak (also while the next Call waits), Kill/Kill(123)/panic/Exit(105) Down and Exit reasons, Call/Monitor/Link of a dead Actor (NoConnection 29 / NoProc 4), Demonitor+Unlink cancel |
| traffic | both directions | 4 s of Send bursts (4 × 1 KiB) + Call: no fence, one session, every reply matched, budgets back to zero |
| domain-restart | restart on the remote host and on the local host | `SIGUSR1` rebuilds domain 1 twice (drain with app-drain-ms 500, restart, wait for Ready) while the client holds a Call/Monitor/Link on it: NoConnection + exactly one Down and Exit, no other domain rebuilt, no `rebuild_failed`, domain 2's Actor on the same process stays reachable, old Actor/door rejected, new boot (`[domain 1/3]`), peer session never disconnected |
| discovery (mTLS) | all four placements | B bootstraps, A and C join with B's address only, form a direct A–C session and Call each other's second domain; B leaves (owner LEAVE/tombstone recorded by both) and A–C keeps working |

Results (after the late-Reply fix, `COUNT=3`, 25 subtests per run): 75/75
passed in 810 s. Semantics transcripts (29 lines) were identical in every
run and direction. The traffic scenario completed 71–162 iterations of
(4 × 1 KiB Sends + Send + Call) in 4 s with no fence and budgets back to zero.
Before the fix, one of three runs failed `semantics/tls/remote-to-local` with
"reply after late completion" (see below); the same run also showed a traffic
run below its first, too strict, throughput floor (27 iterations; the check
is now a progress floor of 10, not a performance bound).

Command (Mac, workstation tree at `/tmp/gogo-wp11mh` built with
`make peer-server peer-server-tls peer-worker-images`):

```sh
GOGO_PEER_REMOTE=workstation GOGO_PEER_REMOTE_ADDR=192.168.1.96 \
GOGO_PEER_LOCAL_ADDR=192.168.1.16 GOGO_PEER_REMOTE_BUILD=/tmp/gogo-wp11mh/build \
make test-peer-multihost
```

## Part 2: network namespaces (workstation, Linux 6.17)

`tools/peer-netns-faults.sh` builds the binaries, compiles the test binary and
runs it with sudo. Each scenario run creates namespaces `<prefix>t<n>-hub`
(a bridge) and `<prefix>t<n>-n0..3` (one veth each, 10.231.n.0/24). netem
qdiscs and iptables rules are added only inside those namespaces; nothing on
the host's interfaces, routes, firewall or qdiscs changes. The test deletes
its namespaces in `t.Cleanup`, and the script's `trap` kills any process left
in namespaces named exactly `<prefix>t<n>-hub` or `<prefix>t<n>-n<i>` and
deletes them on every exit (the prefix is 4–6 characters, `[a-z][a-z0-9]*`). `ip netns list` was
empty after every run. Timing used: `heartbeat-ms=250`,
`heartbeat-timeout-ms=1500`, `handshake-ms=1000`, `connect-ms=1000`.

| Scenario | Fault | Checks |
|---|---|---|
| partition-both[-tls] / partition-oneway | iptables DROP A↔B (or only A→B) for > heartbeat timeout, then heal | A detects within timeout + 1.5 s slack (measured 1.66–1.78 s); the in-flight Call fails NoConnection with exactly one Down; C→A traffic (same process A) never fails; A reconnects after the heal (0.4–0.7 s) and continues; no replay; budgets idle |
| latency-jitter-loss | netem 40±20 ms, 1 % loss on A and B | progress, no stray/late message, budgets idle |
| late-completions | netem +100 ms on B with 60 ms Call timeout, then removed | dozens of timeouts, every late Reply dropped, **no NoConnection**, same session continues after the delay is removed |
| reconnect-storm[-tls] | 8 × (1.8 s partition, 0.2–0.9 s heal) while C is SIGKILLed/restarted 3 × | mesh converges (≤ 35 s, bounded by dial backoff), traffic resumes, no pending handshakes, budgets idle |
| wrong-psk / wrong-cluster / wrong-ca-tls / wrong-cluster-tls | C with a wrong PSK, a different cluster ID, a certificate from another CA, or another cluster (cert and config) | C never authenticates (0 sessions, `authenticated=0`); A–B traffic unaffected; budgets idle |
| half-open-handshake[-tls] | 40 TCP connections from a 4th namespace, half sending 3 bytes, all stalling 3 s; `max-pending=8` | 8 pending handshakes time out, 32 are refused at accept; the existing A–B session is unaffected; no pending entry remains |
| slow-consumer | bursts of 200 × 2 KiB Sends (> 64-frame channel queue) to a worker sleeping 20 ms per message, B limited to 4 Mbit/s | every burst fences the A–B session explicitly (`fenced_full` = number of bursts), Call/Monitor fail once, no replay, every node's peak ≤ its limit, C→A unaffected, budgets idle |
| kill9-restart | B SIGKILLed 3 × during traffic and restarted | 3 Downs, 4 sessions, C→A unaffected, budgets idle |
| remote-oom | the remote worker grows its heap until its VM (16 MiB) refuses | exactly one Down with reason OutOfMemory (2); the peer session stays up; traffic continues on a new worker |
| shutdown-race[-tls] | SIGTERM B during bursts; then SIGTERM A and C at the same instant during C→A bursts | B exits 0 within 4 s (drain-ms 1000), A observes NoConnection/Down; A and C both exit 0 within 5 s, no crash |

Results on the workstation with the fixed runtime:

- `tools/peer-netns-faults.sh` (3 runs of each of 18 scenarios): 54/54 passed
  in about 15 minutes. Partition detection 1.66–1.78 s with a 1.5 s heartbeat
  timeout; reconnection 0.42–0.70 s after the heal; storm convergence from
  0.3 ms to 8.6 s (one earlier run exceeded the original 5 s bound, which is
  why the bound is now the backoff cap); late-completions 45–50 timeouts per
  run and zero NoConnection; slow-consumer 32–40 explicit fences per run.
- `SAN=1` (ASan + UBSan + LeakSanitizer servers), 12 scenarios × 2 runs:
  partition-both[-tls], late-completions, reconnect-storm-tls, wrong-ca-tls,
  half-open-handshake[-tls], slow-consumer, kill9-restart, remote-oom,
  shutdown-race[-tls]: 24/24 passed, no sanitizer report. (SIGKILLed
  processes cannot report leaks; every SIGTERM-stopped process ran LSan.)
- Before the fix, late-completions failed every run (NoConnection after a few
  late Replies, `result=forged` in the dialer's candidate diagnostics).

## Bug found and fixed

**A late Reply failed the whole peer session** (`8532b4f6`). When a Call timed
out, `call_done` released its pending entry; the Reply that arrived later
found no entry and `peer_dispatch_receive` returned `PEER_FORGED`, which the
bridge treats as a protocol violation: it failed the route, so every other
Call and watch on that peer pair (or local domain pair) got NoConnection and
the session reconnected. This contradicted design §11 ("discard late replies
that cannot be matched"). It showed up as NoConnection in the netns
late-completion scenario and as an intermittent `semantics` failure across
the two hosts (the session had not yet reconnected when the next Call ran).
The receiver now drops a Reply whose serial this VM issued but no longer waits
for as `PEER_STALE` before decoding and counts it (`late_replies` in the
`--stats-ms` queue line, so a peer naming old serials is observable); a
serial never issued, or a Reply that does not match the Call its caller still
waits on (target Actor, route, incarnation), stays forged.
Regression tests: `late_reply` in `make test-peer-dispatch` and the
`call-late-overlap` step of `TestPeerWorkersSemantics` (both failed before the
fix).

**Flaky blocking-pool test** (`fb67b080`, test only). `make -j16 test` on
Linux failed once in `test-server-blocking`: the concurrent test checked
`held_bytes`/`completed` right after its owners closed their clients, but a
task cancelled while running stays held until its pool thread returns. 21 of
200 parallel runs failed; with a bounded wait for running tasks, 0 of 256.

Not runtime bugs, fixed in the harness: Go's `syscall.SIGUSR1` is 30 on
macOS, which a numeric `kill -30` turns into SIGPWR (terminate) on Linux.

## Observations and limits

- A burst of more than one channel's 64 queued frames to one remote domain
  fences the session (phase-1 fail-close policy, documented). Applications
  that stream must pace themselves (e.g. a Call every ≤ 64 Sends).
- Per-peer dial backoff grows to a 30 s cap (jittered between half and full
  cap) and is not configurable; after a reconnect storm, convergence can take
  up to that long even though the network is healthy. Only the lower PeerID
  dials, so the higher side cannot shorten it.
- Request/credit round trips dominate cross-host latency: on the ~6 ms LAN the
  traffic scenario completed only 27–162 iterations of (5 Sends + Call) in 4 s,
  and with netem 40±20 ms each iteration took about 300 ms (several RTTs). This
  matches the known demand-driven credit cost; it is recorded, not optimized.
- Domain restart from the CLI is limited to one domain chosen at start-up
  (`--rebuild-on-usr1 ID`).

## Not done

- 24-hour mixed load with peer/domain churn; long-running memory trend.
- TSan builds under namespace faults (ASan/UBSan/LSan subset only).
- Three or more physical hosts, IPv6, NAT, asymmetric MTU, real packet
  reordering beyond netem jitter, CPU throttling of a worker under faults.
- Discovery seed loss under partition (static mode only for netns faults).

## Verification

| Platform | Command | Result |
|---|---|---|
| macOS | `make test` | pass |
| macOS | `make test-peer-server-tls test-peer-dispatch-san test-peer-server-tls-san test-peer-worker-san test-server-blocking-san` | pass |
| macOS | `make CC=clang test-peer-dispatch-tsan test-peer-worker-tsan test-server-blocking-tsan` | pass |
| macOS | `make CC=clang test-peer-server-tls-tsan` | `TestPeerWorkersIdentity` failed once in the target (`hmac/duplicate`: healthy session misclassified) and 1 of 6 standalone reruns (a conflict diagnostic not seen in time). Unmodified main (683b395f) shows the second failure 1 of 10 times under the same TSan build, so this is pre-existing timing flakiness of the identity-diagnostics test; all other tests in the target passed |
| Linux | `make -j16 test` | pass (after the blocking-test fix; the first run hit that flake) |
| Linux | `make test-peer-server-tls test-peer-dispatch-san test-peer-server-tls-san test-peer-worker-san` | pass |
| Linux | `make CC=clang test-peer-dispatch-tsan test-peer-server-tls-tsan test-peer-worker-tsan` | pass |
| Mac + Linux | `make test-peer-multihost` (`COUNT=3`) | 75/75 |
| Linux | `tools/peer-netns-faults.sh` (3 runs each), `SAN=1` subset (2 runs each) | 54/54, 24/24 |

No MCU or `runtime/vm` code changed; `make vmsize` is not affected.
