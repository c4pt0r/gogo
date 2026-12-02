# Peer runtime: performance evaluation (WP11, first pass)

Scope: work package 11 performance items for `gogopeer` / `gogopeer-tls`:
a reproducible matrix, profiles of the hot paths, the direct-vs-reactor gap,
evidence-driven optimizations and an honest reading of the "8 workers ≈ 5x"
target. Fault/stability items (24 h mixed load, churn, OOM, partitions) and
the capacity review are **not** part of this pass.

Everything below is a short closed-loop or fixed-rate microbenchmark on two
development machines that were shared with other agents' test suites. It
locates bottlenecks and compares builds; it is not a capacity statement or a
production guarantee.

## Harness

- Fixture `runtime/server/bench/peer` (wide identity). Per-domain settings
  pick a role: `server` (the door spawns one echo Actor per client Actor),
  `client` (closed loop: one Call in flight per Actor; open loop: a pacer
  issues tickets at a fixed rate per client domain with an in-flight cap),
  `cpu` (independent arithmetic loops, no messages). `bench.work` adds server
  work per request for the mixed workload.
- Latency uses `sys.Config("server.clock_us")`, a synchronous monotonic
  clock served by the peer host (no message round trip). A read costs
  0.35 us on the Linux machine and 0.5 us on the Mac at best (more when the
  domain is contended); each run records its measured cost as
  `clock_read_ns`, and each latency sample contains about one read.
  Histogram: exact below 32 us, then 16 buckets per power of two (<= 6.25%).
- Open loop: tickets due while every worker Actor is busy are counted as
  `capped` failures instead of being queued, so overload shows up as
  failures, not as hidden coordinated omission. Latency counts from ticket
  issue; the pacer's own lateness (1 ms timer granularity) is reported as
  `pacer_mean_late_us` / `pacer_max_late_us`.
- Driver `tools/peerbench` (`make bench-peer PEERBENCH_ARGS=...`): writes
  configs (HMAC PSK or a throwaway CA and mTLS leaf certificates), starts
  processes locally or on an ssh host, samples per-thread CPU at the start
  and end of the window (Linux `/proc/PID/task/*/schedstat`, macOS
  `proc_pidinfo`; host threads are named `gogo-dN`, `gogo-io`,
  `gogo-blocking`), records peak RSS (rusage / `VmHWM`), the last
  `--stats-ms` snapshot (budget peaks and item watermarks, queue/credit
  counters), the load average before/after every case and the environment.
  `peerbench -summary FILE...` prints the tables below.
- Topologies: `cpu` (W domains, CPU loops), `self` (W domains, each calls
  its own echo Actors: same-VM Calls), `local` (one process, W/2 client
  domains call W/2 server domains: in-memory cross-VM transport), `loopback`
  (client process with W client domains, server process with W server
  domains, 127.0.0.1), `lan` (client on the Mac, server on the workstation).
- Not measured directly: per-frame inbox delay and wakeup counts inside the
  runtime (no counters exist). Context switches, wakeup syscalls, malloc
  calls and scheduler delay were taken with `perf stat` / `perf sched` on
  Linux for selected cases (below).

## Environment

| | Linux workstation | Mac |
|---|---|---|
| CPU | AMD Ryzen 9 9950X, 16 cores / 32 threads | Apple M3 Ultra, 32 cores (24P + 8E) |
| Memory | 123 GiB, ~100 GiB used by other services | 512 GiB |
| OS | Ubuntu 24.04, Linux 6.17 | macOS 15.7 |
| Compiler | GCC 13.3 (`-O2 -g`), clang 18 for TSan | Apple clang 17 (`-O2 -g`) |
| Go / OpenSSL | 1.27.1 / 3.0.13 | 1.27.1 / 3.6.5 |
| Network | Wi-Fi (`wlp7s0`) | Wi-Fi (`en1`) |

No CPU pinning, no isolation; other agents ran builds and test suites on
both machines throughout (load averages are in every JSONL record and in the
tables). The LAN path is Wi-Fi on both ends (ICMP RTT 5-47 ms, highly
variable); LAN numbers characterize that link, not the runtime.

## Profiles and the direct-vs-reactor gap

**v1 `--host-reactor` (the 99k vs 35k gap).** Same binary, Go reference
client, one Call in flight (`TestRuntimeBaseline`). `perf stat --per-thread`
per completed Call on the server:

| build | path | calls/s | owner CPU us | reactor CPU us | reactor ctx switches | syscalls (owner + reactor) |
|---|---|--:|--:|--:|--:|--:|
| before | direct (owner does I/O) | 91k | 7.3 | - | - | 7.6 |
| before | reactor | 31k | 7.3 | 31.3 | 0.08 | 12.5 + 15.8 |
| after R1 | direct | 86k | 7.5 | - | - | 7.7 |
| after R1 | reactor | 54k | 7.3 | 8.3 | 2.35 | 11.2 + 16.6 |

(Measured while a `make test` ran on the same machine; the quiet A/B below
has the throughput.) Before the fix the reactor thread used a whole core and
almost never slept: `perf record` put 42% of its samples in
`pthread_mutex_lock/unlock` and 26% in `poll_once`/`controls`. Each pass
locked the reactor mutex once per *configured* slot in `controls()` and
twice more per slot in the readiness loop (512 slots by default), about
1,500 lock pairs per pass, three passes per Call. The work was proportional
to `max_connections`, not to open connections.

After R1 the reactor sleeps between events and costs 8.3 us per Call. The
remaining gap to the synchronous carrier (about 70k vs 95-100k on a quiet
machine) is the hand-off itself: per Call the reactor path adds about two
thread wakeups (pipe write + `epoll_wait` return on each side), about nine
extra syscalls (pipe reads/writes, `epoll_ctl` interest toggles for WRITE)
and a second core's cache traffic, against 7.6 syscalls on one thread for
the direct path. A further candidate, writing queued frames immediately
instead of after a WRITE readiness round (R2), was measured and rejected:
no gain for v1 and -17% for mTLS with 16 Calls in flight.

**gogopeer loopback, one Call in flight (Linux).** Per completed Call, server process, `perf stat --per-thread` with a
`malloc` uprobe (the probe inflates CPU; host load 15-20 from other jobs):

| thread | ctx switches | epoll_wait | epoll_ctl | read | write | recv | send | malloc | CPU us |
|---|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| `gogo-io`, HMAC, before I1 | 3.95 | 6.89 | 5.91 | 38.4 | 10.8 | 8.86 | 2.95 | 6.89 | 54.0 |
| `gogo-io`, HMAC, after I1 | 3.73 | 6.51 | 5.58 | 10.2 | 10.2 | 8.37 | 2.79 | 6.51 | 49.4 |
| `gogo-d1`, HMAC, after I1 | 0.93 | - | - | 1.86 | 1.86 | - | - | 1.86 | 8.3 |
| `gogo-io`, mTLS, before I1 | 3.63 | 6.33 | 5.43 | 35.3 | 9.95 | 8.14 | 2.71 | 17.2 | 60.6 |
| both workers, same-process cross-domain, after I1 | 1.82 | - | - | 3.53 | 3.53 | - | - | 2.70 | 14.4 |

(`read`/`write` are wake-pipe acks and wakes; workers also make 1.9/3.5
`poll` calls per Call.) `perf sched latency` over one second: average
wakeup-to-run delay 3-16 us per thread, maximum 9-333 us. The I/O thread
wakes ~6.5 times per Call: each Call is three frames in each direction (see
credit below), each frame a readiness round and a hand-off to or from a
worker through a wake pipe.

Copies per Actor message, from the code: the sender encodes from its heap
straight into a reserved host buffer; for the network the I/O thread copies
that payload into the wire frame (computing the MAC) and the kernel copies
it again; on receive the kernel copies into the reactor RX buffer and the
I/O thread copies the payload into the receiver's pre-granted credit buffer;
the receiver decodes into its heap. That is two user-space buffer copies
per side on the network path and none between local domains (encode into
the destination inbox, decode there). Allocation: about two `malloc` per
wire frame in the I/O thread (RX and TX buffers) plus one per message in
the worker; no pool.

Three structural costs dominate the peer network path:

1. *Demand-driven wire credit.* Every Actor frame on a cold or empty channel
   first sends `CREDIT_REQUEST` and waits for `CREDIT_GRANT`. With one Call
   in flight every request and every reply pays this, so each side receives
   three frames per Call (stats: `rx_frames` = 3.0 x Calls,
   `credit_requests` = Calls per side) and a Call costs three network round
   trips instead of one. This is the largest latency factor
   (loopback p50 ~70 us vs ~13 us for the v1 reactor) and triples per-Call
   framing and HMAC work. Changing it alters reservation/ownership rules
   (e.g. a standing per-channel window or keeping unused grants), so it is
   left as the first design follow-up rather than changed here.
2. *One I/O thread per process.* All sockets, HMAC/TLS, framing, credit
   bookkeeping and the bridge scans run on `gogo-io`. At 16 domains the
   I/O thread is saturated (59% of all process samples) and throughput no
   longer grows with domains (loopback: ~45-55k Calls/s whether 1 or 16
   domains drive it).
3. *HMAC SHA-256 in software.* `experimental-hmac` uses the portable C
   SHA-256: 18% (`block`) + 2% of process samples at 16 domains, ~12% of the
   I/O thread at one domain. mTLS (AES-GCM in OpenSSL) is cheaper per Call:
   in the quieter Linux run TLS throughput was equal or higher than HMAC in
   every loopback row (not in every row of the busy re-run or on the Mac).

**Same-process cross-domain (`local`).** No socket is involved, yet before
B1 the I/O thread used 55% of a core at 2 domains and throughput *fell* from
8 to 16 domains. Every worker drain that released RX storage woke the I/O
owner, whose pass takes the bridge-wide mutex for every route, flow table
slot and endpoint. Contended-lock profiles (`perf record`, frames inside
`__lll_lock_wait` attributed to the first gogopeer caller) put all waits on
the one bridge mutex `ServerPeerBridge.mu`: Send/Call admission
(`transport.ready`, `reserve`, codec policy), per-message validation and
pending accounting in `server_peer_bridge_drain`, and the I/O pass. After
B1/B3 the I/O thread is idle for local traffic, but 16 domains are still not
faster than 8: each cross-domain message takes the bridge mutex about six
times across the two workers. Sharding that lock (per route/endpoint state,
or atomics for the read-mostly route validity checks) is the next step for
cross-domain scaling and is a bridge redesign, not a local fix.

## Optimizations (each its own commit, alternating-build A/B on Linux)

| commit | change | evidence (before -> after) |
|---|---|---|
| R1 `server/reactor: visit only occupied connection slots per pass` | dense active-slot set; one snapshot per pass; `tx_held_bytes` from the aggregate | v1 reactor Call 33.8k/34.5k -> 70.3k/68.1k/s, p50 29 -> 13 us; star relay 16.7k/17.6k -> 27.9k/29.8k; peer loopback c1 12.3k -> 13.3-13.9k |
| B1 `server/peer: wake the I/O owner only for blocked credit grants` | worker drains wake I/O only when a grant waited for RX storage; skip the retiring scan when nothing retires | local 2 domains 130k -> 153k, CPU 15.8 -> 10.1 us/Call, I/O thread 1.64 s -> 0.002 s per 3 s; 8 domains 113-127k -> 149-154k; 16 domains 90k -> 99k; loopback 16 domains 42k -> 45.5k |
| B3 `server/peer: poll worker failure and route changes without the bridge lock` | atomic `failed` and routes-dirty flags | local, 1 Actor per client domain: 8 domains 90-93k -> 106-128k; 16 domains 66-67k -> 80-86k; 16 Actors per domain: within noise |
| I1 `server/inbox: skip the wake-pipe read when the inbox is not latched` | `server_inbox_ack` reads the pipe only while latched, once | per loopback Call: I/O `read()` 38.4 -> 10.2, worker 5.9 -> 1.9, I/O CPU 54.0 -> 49.4 us; local worker `read()` 10.7 -> 3.5 per Call (host load 15-20: counts, not throughput) |

Measured and **not** adopted: R2 eager write (above); a per-domain
statistics lock in the worker loop instead of the runtime mutex (no change
beyond B3). Not implemented for lack of evidence at this scale:

- Hash/active-set indexes for the bridge flow tables: the remaining
  `run_io`/`flows_clean`/`credits` scans are ~6% of the I/O thread at 16
  domains (they are O(domains x 256) per pass and will matter with more
  domains/peers).
- Partial-write head offset: the reactor already keeps `tx_offset`; the
  only compaction `memmove` is in the v1 synchronous `hostnet.c`, and no
  partial writes occurred in these runs.
- Buffer pool / batching: `malloc`/`free` are below 2% of samples; per-Call
  allocation counts are in the table above.

Build names in the raw A/B files `docs/benchmarks/2026-11-30-peer-ab-*.jsonl`
(`*-v1.jsonl`: v1 `TestRuntimeBaseline`): `base` = harness only
(4c706b83), `r1` = R1, `r2` = R1 + eager write (rejected), `w1` = R1 +
worker statistics lock + atomic failed flag (rejected), `b1` = B1, `b2` =
B1 + atomics + statistics lock, `b3` = B3, `build/final` = 88607a6b,
`i1` = I1. Every A/B alternated builds within a round, two rounds.

## Final matrix

3 s window after 1 s warmup, two repetitions per case (median shown, range
in parentheses), 64-byte payloads. `ops/s` is completed Calls per second
(CPU loop iterations for `cpu`). For `local`, W counts both client and
server domains; for `loopback`/`lan` each of the two processes has W
domains. Open loop: `rate` is scheduled Calls per second *per client
domain* (W/2 client domains for `local`, W for `loopback`/`lan`), at most
`cap` in flight per client domain, `work` server loop iterations per
request; `failed` there counts requests refused by the cap (overload), no
request timed out. `CPU us/op` sums all threads of all processes in the
window, including the load generator and clock reads. `load avg` is the
1-minute load before each repetition (LAN: Mac, then workstation).

Peak RSS stayed between 4 and 41 MiB per process; no Call timed out in any
run. Budget peaks (watermarks)
reached at most 16 items per worker RX queue in closed loop (the 16 Calls
in flight) and 34 under the 20k/s open loop. **The process TX queue
(`bridge.tx`) reached its default 256-item limit** in `loop-*-w16-c16`
(16 domains x 16 Calls waiting for credit, 4,200 bytes reserved each for a
64-byte payload): one more concurrent sender would have been refused and,
under the fail-close policy, fenced the peer session. Size `bridge-tx-items`
for the expected number of concurrent remote sends.

### Linux, final re-run (cce069b4, all optimizations)

Re-run at the end as requested. The workstation was **busy**: load average
10-22 from other agents' test suites (see the last column), so the network
rows are lower and noisier than the earlier run below (for example
`loop-hmac-w1-c1` 8.6k at load 22 vs 14.1k at load 9).

| case | topology | sec | W | load | ops/s (range) | p50 us | p99 us | p99.9 us | failed/attempted | CPU us/op | load avg |
|---|---|---|--:|---|--:|--:|--:|--:|--:|--:|---|
| cpu-w1 | cpu | hmac | 1 | CPU loop | 31902667 (30707333..31902667) | - | - | - | 0/0 | - | 10.88 10.33 |
| cpu-w2 | cpu | hmac | 2 | CPU loop | 65205333 (65154000..65205333) | - | - | - | 0/0 | - | 10.30 10.30 |
| cpu-w4 | cpu | hmac | 4 | CPU loop | 126697333 (120936667..126697333) | - | - | - | 0/0 | - | 10.36 10.09 |
| cpu-w8 | cpu | hmac | 8 | CPU loop | 240980000 (235654000..240980000) | - | - | - | 0/0 | - | 10.08 10.39 |
| cpu-w16 | cpu | hmac | 16 | CPU loop | 413484667 (407762000..413484667) | - | - | - | 0/0 | - | 10.68 11.75 |
| self-w1-c4 | self | hmac | 1 | closed c4 | 451595 (414601..451595) | 8 | 15 | 27 | 0/2598589 | 2.4 | 12.49 11.81 |
| self-w2-c4 | self | hmac | 2 | closed c4 | 851975 (827004..851975) | 8 | 15 | 29 | 0/5036936 | 2.4 | 11.43 11.15 |
| self-w4-c4 | self | hmac | 4 | closed c4 | 1661112 (1562624..1661112) | 8 | 16 | 30 | 0/9671209 | 2.5 | 10.50 10.50 |
| self-w8-c4 | self | hmac | 8 | closed c4 | 3137700 (3077709..3137700) | 8 | 16 | 25 | 0/18646227 | 2.6 | 10.46 10.82 |
| self-w16-c4 | self | hmac | 16 | closed c4 | 5376596 (5358005..5376596) | 9 | 17 | 23 | 0/32203803 | 2.9 | 11.64 12.95 |
| local-w2-c1 | local | hmac | 2 | closed c1 | 94455 (94286..94455) | 9 | 17 | 43 | 0/566223 | 12.9 | 14.47 13.63 |
| local-w2-c16 | local | hmac | 2 | closed c16 | 140380 (139855..140380) | 111 | 175 | 223 | 0/840704 | 11.2 | 13.50 13.30 |
| local-w4-c1 | local | hmac | 4 | closed c1 | 102064 (87739..102064) | 19 | 45 | 735 | 0/569409 | 21.7 | 12.56 11.95 |
| local-w4-c16 | local | hmac | 4 | closed c16 | 147696 (146151..147696) | 199 | 463 | 1535 | 0/881542 | 18.2 | 11.56 11.56 |
| local-w8-c1 | local | hmac | 8 | closed c1 | 100584 (100232..100584) | 33 | 95 | 991 | 0/602450 | 30.8 | 11.03 10.95 |
| local-w8-c16 | local | hmac | 8 | closed c16 | 143824 (130750..143824) | 431 | 1791 | 3327 | 0/823722 | 35.1 | 13.27 15.97 |
| local-w16-c1 | local | hmac | 16 | closed c1 | 88535 (88450..88535) | 83 | 199 | 1151 | 0/530955 | 49.2 | 17.26 18.92 |
| local-w16-c16 | local | hmac | 16 | closed c16 | 112700 (109917..112700) | 1087 | 3455 | 5375 | 0/667851 | 49.9 | 19.57 20.00 |
| loop-hmac-w1-c1 | loopback | hmac | 1 | closed c1 | 8646 (6660..8646) | 103 | 1151 | 2047 | 0/45916 | 127.8 | 22.00 22.08 |
| loop-hmac-w1-c16 | loopback | hmac | 1 | closed c16 | 55887 (54919..55887) | 287 | 543 | 703 | 0/332419 | 46.8 | 20.80 19.37 |
| loop-hmac-w2-c1 | loopback | hmac | 2 | closed c1 | 23761 (23679..23761) | 79 | 135 | 207 | 0/142320 | 85.5 | 19.37 17.98 |
| loop-hmac-w2-c16 | loopback | hmac | 2 | closed c16 | 52629 (51958..52629) | 639 | 927 | 1087 | 0/313761 | 52.3 | 16.86 15.75 |
| loop-hmac-w4-c1 | loopback | hmac | 4 | closed c1 | 25346 (25345..25346) | 159 | 239 | 335 | 0/152072 | 93.6 | 14.73 14.11 |
| loop-hmac-w4-c16 | loopback | hmac | 4 | closed c16 | 53291 (52931..53291) | 1215 | 1791 | 3071 | 0/318665 | 55.9 | 13.30 12.55 |
| loop-hmac-w8-c1 | loopback | hmac | 8 | closed c1 | 29558 (29150..29558) | 271 | 415 | 543 | 0/176124 | 91.3 | 12.19 11.53 |
| loop-hmac-w8-c16 | loopback | hmac | 8 | closed c16 | 45672 (44400..45672) | 2943 | 3711 | 3839 | 0/270214 | 71.3 | 11.41 10.66 |
| loop-hmac-w16-c1 | loopback | hmac | 16 | closed c1 | 30804 (20485..30804) | 671 | 2431 | 3839 | 0/153867 | 116.9 | 10.04 9.56 |
| loop-hmac-w16-c16 | loopback | hmac | 16 | closed c16 | 36570 (34448..36570) | 7423 | 12799 | 15359 | 0/213056 | 86.8 | 9.56 11.28 |
| loop-tls-w1-c1 | loopback | tls | 1 | closed c1 | 13518 (13278..13518) | 75 | 123 | 175 | 0/80388 | 100.6 | 12.70 11.92 |
| loop-tls-w1-c16 | loopback | tls | 1 | closed c16 | 62514 (57580..62514) | 287 | 463 | 639 | 0/360282 | 45.6 | 11.44 11.41 |
| loop-tls-w2-c1 | loopback | tls | 2 | closed c1 | 19744 (19156..19744) | 99 | 183 | 1087 | 0/116701 | 100.0 | 10.90 10.50 |
| loop-tls-w2-c16 | loopback | tls | 2 | closed c16 | 66954 (37278..66954) | 495 | 12799 | 51199 | 0/312696 | 55.1 | 11.02 11.90 |
| loop-tls-w4-c1 | loopback | tls | 4 | closed c1 | 25343 (23322..25343) | 159 | 367 | 1855 | 0/145995 | 102.0 | 13.11 13.18 |
| loop-tls-w4-c16 | loopback | tls | 4 | closed c16 | 62224 (60357..62224) | 991 | 2943 | 4607 | 0/367743 | 50.4 | 13.09 13.16 |
| loop-tls-w8-c1 | loopback | tls | 8 | closed c1 | 26729 (25069..26729) | 303 | 703 | 2303 | 0/155395 | 107.5 | 13.47 13.75 |
| loop-tls-w8-c16 | loopback | tls | 8 | closed c16 | 61358 (54593..61358) | 2303 | 4607 | 6143 | 0/347852 | 62.6 | 14.09 14.89 |
| loop-tls-w16-c1 | loopback | tls | 16 | closed c1 | 33274 (32947..33274) | 495 | 703 | 863 | 0/198661 | 98.3 | 14.49 14.45 |
| loop-tls-w16-c16 | loopback | tls | 16 | closed c16 | 47650 (46729..47650) | 5631 | 6911 | 7679 | 0/283137 | 82.5 | 14.45 13.62 |
| open-local-hmac-w4-r1000 | local | hmac | 4 | open 1000/s cap 64 work 200 | 1999 (1999..1999) | 25 | 53 | 83 | 0/11996 | 34.8 | 13.97 13.17 |
| open-local-hmac-w4-r5000 | local | hmac | 4 | open 5000/s cap 64 work 200 | 9999 (9997..9999) | 55 | 119 | 159 | 0/59990 | 23.1 | 12.60 12.79 |
| open-local-hmac-w4-r20000 | local | hmac | 4 | open 20000/s cap 64 work 200 | 39998 (39995..39998) | 183 | 447 | 671 | 0/239979 | 21.7 | 12.08 11.84 |
| open-loopback-hmac-w4-r1000 | loopback | hmac | 4 | open 1000/s cap 64 work 200 | 3999 (3998..3999) | 127 | 247 | 367 | 0/23991 | 139.1 | 12.17 11.36 |
| open-loopback-hmac-w4-r5000 | loopback | hmac | 4 | open 5000/s cap 64 work 200 | 19996 (19994..19996) | 271 | 607 | 991 | 0/119971 | 84.3 | 11.33 11.54 |
| open-loopback-hmac-w4-r20000 | loopback | hmac | 4 | open 20000/s cap 64 work 200 | 50584 (49087..50584) | 5119 | 7679 | 8191 | 180971/479984 | 68.9 | 10.86 10.15 |
| open-loopback-tls-w4-r1000 | loopback | tls | 4 | open 1000/s cap 64 work 200 | 3999 (3999..3999) | 135 | 271 | 399 | 0/23992 | 142.2 | 10.15 9.50 |
| open-loopback-tls-w4-r5000 | loopback | tls | 4 | open 5000/s cap 64 work 200 | 19998 (19997..19998) | 247 | 575 | 735 | 0/119984 | 79.0 | 9.37 8.86 |
| open-loopback-tls-w4-r20000 | loopback | tls | 4 | open 20000/s cap 64 work 200 | 65410 (65143..65410) | 3839 | 6143 | 6911 | 88321/479981 | 59.4 | 9.28 9.89 |

### Linux, earlier run (88607a6b: R1, B1, B3; before I1), load 3-11

| case | topology | sec | W | load | ops/s (range) | p50 us | p99 us | p99.9 us | failed/attempted | CPU us/op | load avg |
|---|---|---|--:|---|--:|--:|--:|--:|--:|--:|---|
| cpu-w1 | cpu | hmac | 1 | CPU loop | 33224667 (33157333..33224667) | - | - | - | 0/0 | - | 3.85 3.85 |
| cpu-w2 | cpu | hmac | 2 | CPU loop | 65841333 (65832000..65841333) | - | - | - | 0/0 | - | 3.62 3.49 |
| cpu-w4 | cpu | hmac | 4 | CPU loop | 128330000 (127004667..128330000) | - | - | - | 0/0 | - | 3.45 3.82 |
| cpu-w8 | cpu | hmac | 8 | CPU loop | 248613333 (242337333..248613333) | - | - | - | 0/0 | - | 3.91 4.48 |
| cpu-w16 | cpu | hmac | 16 | CPU loop | 416210000 (361538667..416210000) | - | - | - | 0/0 | - | 4.92 6.05 |
| self-w1-c4 | self | hmac | 1 | closed c4 | 470482 (432157..470482) | 8 | 15 | 17 | 0/2707916 | 2.3 | 7.33 7.54 |
| self-w2-c4 | self | hmac | 2 | closed c4 | 891004 (841913..891004) | 8 | 15 | 19 | 0/5198751 | 2.4 | 7.58 7.58 |
| self-w4-c4 | self | hmac | 4 | closed c4 | 1770846 (1741653..1770846) | 8 | 14 | 16 | 0/10537498 | 2.3 | 8.33 8.71 |
| self-w8-c4 | self | hmac | 8 | closed c4 | 3536803 (3404621..3536803) | 8 | 15 | 17 | 0/20824271 | 2.3 | 9.29 9.35 |
| self-w16-c4 | self | hmac | 16 | closed c4 | 6078125 (5888531..6078125) | 9 | 17 | 21 | 0/35899967 | 2.7 | 9.40 10.01 |
| local-w2-c1 | local | hmac | 2 | closed c1 | 106266 (105853..106266) | 9 | 13 | 20 | 0/636356 | 12.0 | 10.65 10.44 |
| local-w2-c16 | local | hmac | 2 | closed c16 | 153839 (153256..153839) | 103 | 143 | 167 | 0/921284 | 10.0 | 10.08 9.59 |
| local-w4-c1 | local | hmac | 4 | closed c1 | 144622 (141551..144622) | 13 | 23 | 35 | 0/858518 | 16.3 | 8.99 8.99 |
| local-w4-c16 | local | hmac | 4 | closed c16 | 187259 (184504..187259) | 167 | 335 | 831 | 0/1115290 | 15.0 | 8.75 8.53 |
| local-w8-c1 | local | hmac | 8 | closed c1 | 117170 (113700..117170) | 33 | 71 | 95 | 0/692612 | 33.5 | 8.64 8.51 |
| local-w8-c16 | local | hmac | 8 | closed c16 | 141271 (137907..141271) | 463 | 767 | 1599 | 0/837533 | 42.9 | 8.15 7.98 |
| local-w16-c1 | local | hmac | 16 | closed c1 | 90835 (88911..90835) | 87 | 159 | 199 | 0/539237 | 81.0 | 8.06 8.14 |
| local-w16-c16 | local | hmac | 16 | closed c16 | 102398 (102212..102398) | 1279 | 1791 | 3455 | 0/613831 | 130.9 | 8.21 9.07 |
| loop-hmac-w1-c1 | loopback | hmac | 1 | closed c1 | 14135 (14069..14135) | 71 | 103 | 167 | 0/84612 | 95.3 | 9.71 9.17 |
| loop-hmac-w1-c16 | loopback | hmac | 1 | closed c16 | 54861 (54108..54861) | 303 | 447 | 1087 | 0/326905 | 48.3 | 9.17 8.83 |
| loop-hmac-w2-c1 | loopback | hmac | 2 | closed c1 | 22330 (21772..22330) | 87 | 135 | 231 | 0/132307 | 90.9 | 8.45 8.01 |
| loop-hmac-w2-c16 | loopback | hmac | 2 | closed c16 | 58497 (58096..58497) | 543 | 863 | 1535 | 0/349777 | 47.1 | 7.77 7.55 |
| loop-hmac-w4-c1 | loopback | hmac | 4 | closed c1 | 29968 (28275..29968) | 135 | 239 | 927 | 0/174730 | 83.6 | 7.58 7.46 |
| loop-hmac-w4-c16 | loopback | hmac | 4 | closed c16 | 56833 (55222..56833) | 1151 | 1983 | 3967 | 0/336166 | 53.7 | 7.34 7.07 |
| loop-hmac-w8-c1 | loopback | hmac | 8 | closed c1 | 35430 (35318..35430) | 223 | 351 | 607 | 0/212245 | 75.4 | 6.75 6.45 |
| loop-hmac-w8-c16 | loopback | hmac | 8 | closed c16 | 50281 (47477..50281) | 2687 | 4351 | 6143 | 0/293276 | 66.3 | 6.01 6.01 |
| loop-hmac-w16-c1 | loopback | hmac | 16 | closed c1 | 36222 (35664..36222) | 447 | 639 | 1215 | 0/215658 | 81.6 | 5.93 6.09 |
| loop-hmac-w16-c16 | loopback | hmac | 16 | closed c16 | 46132 (45863..46132) | 5631 | 7935 | 9215 | 0/275984 | 71.6 | 5.69 5.47 |
| loop-tls-w1-c1 | loopback | tls | 1 | closed c1 | 16822 (16733..16822) | 59 | 83 | 119 | 0/100665 | 85.9 | 5.27 5.17 |
| loop-tls-w1-c16 | loopback | tls | 1 | closed c16 | 75928 (71786..75928) | 215 | 351 | 495 | 0/443141 | 37.2 | 4.76 4.62 |
| loop-tls-w2-c1 | loopback | tls | 2 | closed c1 | 26220 (25899..26220) | 75 | 111 | 167 | 0/156357 | 82.3 | 4.41 4.29 |
| loop-tls-w2-c16 | loopback | tls | 2 | closed c16 | 81528 (80356..81528) | 399 | 671 | 927 | 0/485651 | 36.8 | 4.11 4.02 |
| loop-tls-w4-c1 | loopback | tls | 4 | closed c1 | 37788 (37532..37788) | 107 | 151 | 239 | 0/225960 | 65.8 | 3.70 3.40 |
| loop-tls-w4-c16 | loopback | tls | 4 | closed c16 | 88396 (88126..88396) | 735 | 1087 | 1471 | 0/529567 | 39.2 | 3.40 3.29 |
| loop-tls-w8-c1 | loopback | tls | 8 | closed c1 | 42600 (41159..42600) | 191 | 335 | 767 | 0/251277 | 67.9 | 3.19 3.09 |
| loop-tls-w8-c16 | loopback | tls | 8 | closed c16 | 76847 (76527..76847) | 1599 | 2559 | 2687 | 0/460123 | 49.2 | 3.00 2.84 |
| loop-tls-w16-c1 | loopback | tls | 16 | closed c1 | 41757 (41071..41757) | 383 | 575 | 767 | 0/248485 | 81.4 | 3.02 3.25 |
| loop-tls-w16-c16 | loopback | tls | 16 | closed c16 | 58494 (56910..58494) | 4607 | 5887 | 6399 | 0/346214 | 71.0 | 3.31 3.29 |
| open-local-hmac-w4-r1000 | local | hmac | 4 | open 1000/s cap 64 work 200 | 1999 (1999..1999) | 21 | 43 | 67 | 0/11996 | 30.8 | 3.35 3.08 |
| open-local-hmac-w4-r5000 | local | hmac | 4 | open 5000/s cap 64 work 200 | 9997 (9997..9997) | 63 | 123 | 167 | 0/59981 | 24.9 | 2.91 2.91 |
| open-local-hmac-w4-r20000 | local | hmac | 4 | open 20000/s cap 64 work 200 | 39996 (39994..39996) | 159 | 319 | 399 | 0/239972 | 18.8 | 2.84 2.69 |
| open-loopback-hmac-w4-r1000 | loopback | hmac | 4 | open 1000/s cap 64 work 200 | 3999 (3999..3999) | 119 | 183 | 239 | 0/23992 | 141.9 | 2.47 2.36 |
| open-loopback-hmac-w4-r5000 | loopback | hmac | 4 | open 5000/s cap 64 work 200 | 19997 (19996..19997) | 255 | 463 | 735 | 0/119979 | 63.7 | 2.17 1.99 |
| open-loopback-hmac-w4-r20000 | loopback | hmac | 4 | open 20000/s cap 64 work 200 | 58876 (58524..58876) | 4351 | 6655 | 8191 | 127790/479991 | 57.4 | 2.15 2.22 |
| open-loopback-tls-w4-r1000 | loopback | tls | 4 | open 1000/s cap 64 work 200 | 3998 (3998..3998) | 99 | 175 | 255 | 0/23990 | 129.9 | 2.77 2.62 |
| open-loopback-tls-w4-r5000 | loopback | tls | 4 | open 5000/s cap 64 work 200 | 19995 (19994..19995) | 207 | 399 | 607 | 0/119968 | 58.0 | 2.41 2.30 |
| open-loopback-tls-w4-r20000 | loopback | tls | 4 | open 20000/s cap 64 work 200 | 79833 (74609..79833) | 287 | 4607 | 4863 | 16666/479990 | 48.8 | 2.30 2.28 |

### macOS, final re-run (cce069b4), load 6-11

The earlier macOS run (88607a6b, load 6-14) is in
`2026-11-30-peer-matrix-mac-88607a6b.jsonl` and agrees within noise.

| case | topology | sec | W | load | ops/s (range) | p50 us | p99 us | p99.9 us | failed/attempted | CPU us/op | load avg |
|---|---|---|--:|---|--:|--:|--:|--:|--:|--:|---|
| cpu-w1 | cpu | hmac | 1 | CPU loop | 20182000 (19803333..20182000) | - | - | - | 0/0 | - | 7.06 6.65 |
| cpu-w2 | cpu | hmac | 2 | CPU loop | 38847333 (38450667..38847333) | - | - | - | 0/0 | - | 6.44 6.40 |
| cpu-w4 | cpu | hmac | 4 | CPU loop | 76048000 (75986000..76048000) | - | - | - | 0/0 | - | 6.13 6.28 |
| cpu-w8 | cpu | hmac | 8 | CPU loop | 152997333 (151961333..152997333) | - | - | - | 0/0 | - | 5.94 5.94 |
| cpu-w16 | cpu | hmac | 16 | CPU loop | 302242000 (296148000..302242000) | - | - | - | 0/0 | - | 6.34 7.44 |
| self-w1-c4 | self | hmac | 1 | closed c4 | 342879 (337077..342879) | 11 | 14 | 24 | 0/2039867 | 3.0 | 8.28 7.78 |
| self-w2-c4 | self | hmac | 2 | closed c4 | 638873 (616449..638873) | 12 | 15 | 30 | 0/3765967 | 3.2 | 9.96 9.56 |
| self-w4-c4 | self | hmac | 4 | closed c4 | 1224304 (1184324..1224304) | 12 | 17 | 67 | 0/7225883 | 3.4 | 9.11 9.11 |
| self-w8-c4 | self | hmac | 8 | closed c4 | 1933275 (1882991..1933275) | 15 | 24 | 35 | 0/11448797 | 4.2 | 8.86 9.27 |
| self-w16-c4 | self | hmac | 16 | closed c4 | 1119749 (1097491..1119749) | 41 | 239 | 511 | 0/6651719 | 14.1 | 9.57 8.88 |
| local-w2-c1 | local | hmac | 2 | closed c1 | 52105 (50469..52105) | 18 | 33 | 75 | 0/307720 | 20.1 | 8.88 8.57 |
| local-w2-c16 | local | hmac | 2 | closed c16 | 86480 (80805..86480) | 191 | 479 | 767 | 0/501856 | 18.5 | 8.12 8.11 |
| local-w4-c1 | local | hmac | 4 | closed c1 | 51925 (51913..51925) | 33 | 159 | 271 | 0/311514 | 40.6 | 7.78 7.48 |
| local-w4-c16 | local | hmac | 4 | closed c16 | 103199 (85147..103199) | 335 | 1087 | 1599 | 0/565037 | 31.0 | 7.36 7.49 |
| local-w8-c1 | local | hmac | 8 | closed c1 | 44806 (38734..44806) | 91 | 367 | 607 | 0/250621 | 101.5 | 7.37 9.10 |
| local-w8-c16 | local | hmac | 8 | closed c16 | 82450 (80367..82450) | 799 | 1279 | 1407 | 0/488453 | 75.0 | 9.42 9.62 |
| local-w16-c1 | local | hmac | 16 | closed c1 | 31113 (29712..31113) | 247 | 799 | 1151 | 0/182473 | 287.3 | 8.93 8.93 |
| local-w16-c16 | local | hmac | 16 | closed c16 | 74783 (70796..74783) | 1727 | 4095 | 5375 | 0/436739 | 187.4 | 8.86 9.43 |
| loop-hmac-w1-c1 | loopback | hmac | 1 | closed c1 | 6344 (5554..6344) | 159 | 607 | 735 | 0/35693 | 167.6 | 9.95 9.40 |
| loop-hmac-w1-c16 | loopback | hmac | 1 | closed c16 | 40081 (36703..40081) | 415 | 1023 | 1343 | 0/230353 | 75.6 | 8.88 8.65 |
| loop-hmac-w2-c1 | loopback | hmac | 2 | closed c1 | 11058 (10748..11058) | 183 | 255 | 319 | 0/65417 | 143.2 | 8.36 7.93 |
| loop-hmac-w2-c16 | loopback | hmac | 2 | closed c16 | 41829 (38397..41829) | 799 | 2047 | 2431 | 0/240678 | 79.3 | 7.62 7.41 |
| loop-hmac-w4-c1 | loopback | hmac | 4 | closed c1 | 16135 (15635..16135) | 255 | 383 | 1855 | 0/95309 | 121.8 | 7.37 7.18 |
| loop-hmac-w4-c16 | loopback | hmac | 4 | closed c16 | 34578 (32213..34578) | 1919 | 4095 | 4607 | 0/200373 | 128.1 | 8.05 8.05 |
| loop-hmac-w8-c1 | loopback | hmac | 8 | closed c1 | 18589 (18524..18589) | 399 | 1279 | 1535 | 0/111341 | 144.2 | 7.88 7.65 |
| loop-hmac-w8-c16 | loopback | hmac | 8 | closed c16 | 31923 (31037..31923) | 4095 | 6399 | 11263 | 0/188879 | 151.8 | 7.20 6.94 |
| loop-hmac-w16-c1 | loopback | hmac | 16 | closed c1 | 20253 (16994..20253) | 831 | 2303 | 5631 | 0/111741 | 205.9 | 6.95 7.11 |
| loop-hmac-w16-c16 | loopback | hmac | 16 | closed c16 | 28678 (24525..28678) | 9727 | 16383 | 18431 | 0/159609 | 196.8 | 7.26 7.48 |
| loop-tls-w1-c1 | loopback | tls | 1 | closed c1 | 6182 (5537..6182) | 167 | 607 | 735 | 0/35157 | 167.5 | 10.09 9.60 |
| loop-tls-w1-c16 | loopback | tls | 1 | closed c16 | 47006 (42695..47006) | 351 | 1151 | 1407 | 0/269102 | 65.7 | 8.91 8.52 |
| loop-tls-w2-c1 | loopback | tls | 2 | closed c1 | 10362 (10122..10362) | 199 | 303 | 4095 | 0/61454 | 134.3 | 7.91 7.84 |
| loop-tls-w2-c16 | loopback | tls | 2 | closed c16 | 48416 (40706..48416) | 703 | 1855 | 2943 | 0/267366 | 78.4 | 7.84 10.66 |
| loop-tls-w4-c1 | loopback | tls | 4 | closed c1 | 16850 (14972..16850) | 231 | 895 | 4351 | 0/95465 | 134.2 | 10.76 10.38 |
| loop-tls-w4-c16 | loopback | tls | 4 | closed c16 | 37146 (35378..37146) | 1791 | 3711 | 5119 | 0/217570 | 120.6 | 9.87 11.08 |
| loop-tls-w8-c1 | loopback | tls | 8 | closed c1 | 21994 (18698..21994) | 383 | 1215 | 4607 | 0/122077 | 147.3 | 10.99 10.75 |
| loop-tls-w8-c16 | loopback | tls | 8 | closed c16 | 30037 (29634..30037) | 4351 | 7679 | 11775 | 0/179014 | 181.9 | 10.53 10.01 |
| loop-tls-w16-c1 | loopback | tls | 16 | closed c1 | 21609 (19881..21609) | 767 | 1919 | 2303 | 0/124470 | 195.3 | 10.01 9.85 |
| loop-tls-w16-c16 | loopback | tls | 16 | closed c16 | 28024 (26963..28024) | 9727 | 14847 | 19455 | 0/164962 | 205.3 | 9.14 8.73 |
| open-local-hmac-w4-r1000 | local | hmac | 4 | open 1000/s cap 64 work 200 | 1999 (1999..1999) | 41 | 399 | 1791 | 0/11993 | 54.5 | 8.73 8.67 |
| open-local-hmac-w4-r5000 | local | hmac | 4 | open 5000/s cap 64 work 200 | 9999 (9998..9999) | 103 | 575 | 1215 | 0/59989 | 42.9 | 8.21 7.72 |
| open-local-hmac-w4-r20000 | local | hmac | 4 | open 20000/s cap 64 work 200 | 39999 (39998..39999) | 335 | 895 | 2047 | 3/239994 | 34.2 | 7.50 7.06 |
| open-loopback-hmac-w4-r1000 | loopback | hmac | 4 | open 1000/s cap 64 work 200 | 3999 (3999..3999) | 335 | 1087 | 3071 | 0/23992 | 210.9 | 6.81 6.59 |
| open-loopback-hmac-w4-r5000 | loopback | hmac | 4 | open 5000/s cap 64 work 200 | 19998 (19997..19998) | 271 | 735 | 3455 | 0/119987 | 127.1 | 6.30 6.52 |
| open-loopback-hmac-w4-r20000 | loopback | hmac | 4 | open 20000/s cap 64 work 200 | 28106 (25191..28106) | 8703 | 43007 | 98303 | 320092/479983 | 156.5 | 6.31 6.69 |
| open-loopback-tls-w4-r1000 | loopback | tls | 4 | open 1000/s cap 64 work 200 | 3999 (3998..3999) | 303 | 3455 | 6911 | 0/23990 | 192.1 | 6.23 6.05 |
| open-loopback-tls-w4-r5000 | loopback | tls | 4 | open 5000/s cap 64 work 200 | 19998 (19978..19998) | 335 | 9727 | 15359 | 58/119987 | 145.6 | 6.05 6.77 |
| open-loopback-tls-w4-r20000 | loopback | tls | 4 | open 20000/s cap 64 work 200 | 33193 (31694..33193) | 7679 | 17407 | 22527 | 285324/479985 | 146.5 | 6.95 7.75 |

### LAN over Wi-Fi: Mac client, Linux server (88607a6b, before I1)

Both hosts on Wi-Fi; `ping` RTT 4.6-6.2 ms just before the run, 5-47 ms
earlier in the day. A Call with one in flight takes ~19 ms: three round
trips (credit request/grant, request, reply credit) of ~6 ms. One case
(`open-lan-hmac-w4-r5000`, first repetition) failed to set up: the client's
`Call` to the remote door returned `NoConnection` (recorded as an `error`
record in the JSONL); the second repetition ran. No other errors; open-loop
failures are cap refusals under overload.

| case | topology | sec | W | load | ops/s (range) | p50 us | p99 us | p99.9 us | failed/attempted | CPU us/op | load avg |
|---|---|---|--:|---|--:|--:|--:|--:|--:|--:|---|
| lan-hmac-w1-c1 | lan | hmac | 1 | closed c1 | 49 (39..49) | 19455 | 278527 | 327679 | 0/264 | 299.3 | 12.45 1.68 12.90 1.42 |
| lan-hmac-w1-c16 | lan | hmac | 1 | closed c16 | 435 (324..435) | 32767 | 327679 | 327679 | 0/2277 | 255.9 | 12.00 1.11 14.08 1.08 |
| lan-hmac-w4-c1 | lan | hmac | 4 | closed c1 | 155 (153..155) | 26623 | 38911 | 126975 | 0/925 | 218.9 | 15.17 0.84 13.06 0.71 |
| lan-hmac-w4-c16 | lan | hmac | 4 | closed c16 | 1484 (1243..1484) | 38911 | 557055 | 622591 | 0/8182 | 165.3 | 11.89 0.60 12.51 0.51 |
| lan-hmac-w16-c1 | lan | hmac | 16 | closed c1 | 464 (461..464) | 34815 | 131071 | 131071 | 0/2775 | 444.4 | 11.14 0.40 10.33 0.33 |
| lan-hmac-w16-c16 | lan | hmac | 16 | closed c16 | 4458 (2499..4458) | 59391 | 753663 | 753663 | 0/20871 | 145.1 | 10.36 0.26 11.24 0.22 |
| open-lan-hmac-w4-r1000 | lan | hmac | 4 | open 1000/s cap 64 work 200 | 3796 (3368..3796) | 57343 | 188415 | 196607 | 2497/23989 | 116.3 | 9.83 0.18 9.29 0.75 |
| open-lan-hmac-w4-r5000 | lan | hmac | 4 | open 5000/s cap 64 work 200 | 3337 | 69631 | 475135 | 557055 | 49977/59989 | 106.0 | 9.37 1.93 |
| lan-tls-w1-c1 | lan | tls | 1 | closed c1 | 52 (50..52) | 19455 | 49151 | 118783 | 0/307 | 293.0 | 9.83 2.58 9.03 3.18 |
| lan-tls-w1-c16 | lan | tls | 1 | closed c16 | 489 (307..489) | 31743 | 327679 | 327679 | 0/2389 | 106.9 | 9.23 3.60 10.43 3.82 |
| lan-tls-w4-c1 | lan | tls | 4 | closed c1 | 154 (142..154) | 27647 | 57343 | 118783 | 0/889 | 241.2 | 10.15 4.03 8.97 4.19 |
| lan-tls-w4-c16 | lan | tls | 4 | closed c16 | 1645 (1019..1645) | 38911 | 155647 | 163839 | 0/7992 | 85.7 | 8.26 4.64 6.50 4.84 |
| lan-tls-w16-c1 | lan | tls | 16 | closed c1 | 491 (421..491) | 32767 | 131071 | 139263 | 0/2738 | 230.7 | 10.00 4.78 11.65 4.74 |
| lan-tls-w16-c16 | lan | tls | 16 | closed c16 | 4671 (4112..4671) | 53247 | 245759 | 245759 | 0/26348 | 139.0 | 11.93 4.77 10.34 4.88 |
| open-lan-tls-w4-r1000 | lan | tls | 4 | open 1000/s cap 64 work 200 | 3718 (3628..3718) | 57343 | 155647 | 163839 | 1954/23990 | 106.0 | 11.49 5.04 11.79 4.87 |
| open-lan-tls-w4-r5000 | lan | tls | 4 | open 5000/s cap 64 work 200 | 1974 (1723..1974) | 86015 | 622591 | 655359 | 108875/119965 | 237.3 | 10.13 4.47 9.95 4.67 |

Raw JSONL (environment, per-thread CPU, per-process stats and budget peaks,
load before/after): `docs/benchmarks/2026-11-30-peer-matrix-{linux,mac,lan}.jsonl`
(and `-linux-88607a6b.jsonl` / `-mac-88607a6b.jsonl` for the runs before I1).

## The "8 workers ≈ 5x single-core" target

Design §13.2 defines the initial engineering target as
`E(N) = throughput(N) / (N x throughput(1))`, with at least 5x at 8 workers
for CPU work that has no shared hot spot, and explicitly not for
single-Actor or single-socket sequential load.

| workload (closed loop) | Linux 8 workers | Linux 16 | Mac 8 | Mac 16 |
|---|--:|--:|--:|--:|
| independent CPU loops (`cpu`) | 7.5x (E 0.94) | 12.5x | 7.6x (E 0.95) | 15.0x |
| independent same-VM Calls (`self`, 4 per domain) | 7.5x (E 0.94) | 12.9x | 5.6x (E 0.70) | 3.3x |
| cross-domain Calls, 4/8 client domains vs 1 (`local`, c16) | 0.92x | 0.67x | 0.95x | 0.86x |
| loopback Calls, 8/16 client domains vs 1 (c16) | 0.92x | 0.84x | 0.80x | 0.72x |

Linux columns are from the earlier, quieter run (load 3-10), Mac columns
from the final re-run; the final Linux re-run at load 10-22 gives 7.6x / 13.0x (CPU) and 7.0x / 11.9x (same-VM),
1.02x / 0.80x cross-domain and 0.82x / 0.65x loopback.

The target **is met** for its stated scope on the Linux machine: domains
that do not talk to each other scale almost linearly (16 workers on 16
cores: 12.5-12.9x while other jobs kept the load at 5-10). On the Mac it is
met for CPU loops (7.6x, 15.0x). Same-VM messaging reached 5.6x at 8
workers but fell to 3.3x at 16 in both macOS runs, with other agents keeping
the load average at 6-14 (8 of its 32 cores are efficiency cores; no
pinning). The 16-domain macOS drop was not profiled and remains unexplained;
the Linux machine shows no such drop.

It is **not met, and not approached,** for workloads that cross domains or
use the network: throughput is flat or falls as workers are added, because
the shared bridge mutex (cross-domain) and the single I/O thread (network,
plus credit round trips) serialize them. These are exactly the paths a
multi-domain peer application uses, so the fixed-shard design delivers
parallel *execution* today but not parallel *communication*. Closing that
requires the follow-ups listed below, not more workers.

## Reproduce

```sh
make peer-bench                       # gogopeer, gogopeer-tls, fixture
go run ./tools/peerbench -matrix full -reps 2 -out build/peerbench.jsonl
go run ./tools/peerbench -summary build/peerbench.jsonl
# LAN: server side on an ssh host with the same tree built under BUILD
make BUILD=build/final peer-bench     # on both hosts
go run ./tools/peerbench -build build/final -matrix full -only lan,open-lan \
  -remote HOST -remote-dir /path/to/tree -local-ip A.B.C.D -remote-ip E.F.G.H
```

`-only` takes case-name prefixes (`NAME$` for an exact name), `-ms`/`-warm`
the window and warmup, `-reps` repetitions. The scaling sweep, CPU pinning
(`-cpus`), fan-in and Send workloads, perf/bpftrace probes (`-probe`) and the
`mutexprof` lock profiler are described in the
[server scaling measurements](2026-12-02-server-scaling-measurements.md#tooling-added).

## Verification

On both macOS (Apple clang, kqueue) and Linux (GCC; clang 18 for TSan;
LSan active), at cce069b4: `make test`; `make test-server-san
test-hostnet-san`; `make CC=clang test-server-tsan test-hostnet-tsan`;
`make test-dist-reactor`; `make test-server-workers`;
`make test-peer-worker-san`; `make CC=clang test-peer-worker-tsan`;
`make test-peer-server-tls test-peer-tls-network`;
`make test-peer-tls-network-san test-peer-server-tls-san`;
`make CC=clang test-peer-tls-network-tsan test-peer-server-tls-tsan`;
`make test-peer-network-san test-peer-mux-san test-peer-host-san`;
`make CC=clang test-peer-network-tsan test-peer-mux-tsan test-peer-host-tsan`.
All passed. One earlier macOS TSan run (at 57a28a93, host load 16-19)
failed `TestPeerWorkersIdentity/hmac/restart` waiting for a duplicate-ID
diagnostic; the same test then passed 4 of 4 under TSan on that build and
the whole set passed at cce069b4. New tests: reactor `sparse_slots`
(closing a middle slot, slot reuse, aggregate TX charge) and extra
`wake_latch` checks for acks without a latch. No VM, compiler or MCU code
changed (`make vmsize` not affected).

## Recommended follow-ups (in order of measured impact)

1. Wire credit: keep a standing per-channel window (or keep unused grants
   instead of freeing the egress flow when it empties) so a Call costs one
   round trip, not three. Changes reservation/ownership rules: needs the
   flow-control design and its tests first.
2. Bridge locking: per-route/endpoint state or atomics for the read-mostly
   validity checks on the Send/Call/drain paths; cross-domain throughput
   currently falls beyond 4-8 domains.
3. More than one I/O owner (per-peer or hashed reactors), and a faster MAC
   or default to mTLS: one `gogo-io` thread caps all network traffic.
4. Then the plan's smaller items: active-set indexes for the bridge flow
   tables (now ~6% of the I/O thread at 16 domains), fewer `epoll_ctl`
   WRITE toggles, buffer reuse.

## Not done in this pass

- The redesigns above.
- Inbox delay and wakeup counters inside the runtime; per-frame copy counts
  are from code reading, not instrumentation.
- 2/8/32/64-process clusters, 256-node pressure point, payload sizes other
  than 64 B, the 80/20 and hot-Actor distributions, slow consumers, CPU
  quotas, wired LAN, 24-hour runs and fault injection.
