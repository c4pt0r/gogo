# Server scaling measurements (peer runtime, Linux)

Status: measurement only. No runtime code changed; the multi-I/O-thread
design is written separately from these results. Earlier record:
[peer performance (WP11)](2026-11-30-peer-performance.md); runtime
reference: [peer runtime](../peer-runtime.md).

## Summary

- **Cross-domain traffic in one process gets slower as domains are added.**
  The peak is 2 pairs (4 domains, 182k Calls/s). At 16 pairs it is 61k, and
  CPU per Call grows 14x. The cause is `ServerPeerBridge.mu`: about 20
  acquisitions per Call, 11 of them in `ready()`, and each one does an
  O(route table) scan under the lock. At 4 or more pairs, most of the
  process's cycles go into the kernel futex hash-bucket spinlock (72% at 8
  pairs). Splitting the same load over two processes gives 2.6x.
- **Configured peers make every message slower, including local ones.**
  The route table has 64 slots per configured peer, and both `route_slot()`
  (workers, under the lock) and `terminals()` (I/O thread, one lock pair per
  slot per pass) walk all of it. With 63 unreachable static peers, which
  is about the table size of discovery's default `max-peers` 64, local Calls are
  8-11x slower and loopback Calls 1.5-3.6x slower.
- **One I/O thread caps all network traffic.** The server `gogo-io` thread
  is at 0.90-1.0 core in every network case with more than one Call in
  flight per client domain. Throughput is flat from 1 to
  16 domains and from 1 to 16 client connections (fan-in): 48-57k TLS
  Calls/s across CCDs, 78-87k on one CCD. Independent process pairs on the
  same host scale 2.0x (2 pairs) and 3.8x (4 pairs), so I/O threads that
  share nothing would scale close to linearly.
- **The per-Call I/O cost is per wire frame and per syscall, not per
  byte.** 3.8 KB payloads cost 8% more than 64 B ones. Credit adds 1.5-1.8
  wire frames per data frame, even for bursts of Sends, which do not
  amortize it. Most of the I/O thread is kernel TCP (26-36%),
  syscall entry and time (11-14%) and crypto (TLS 12-14%, HMAC 33%).
  User-space overheads are easy to remove: the I/O thread wakes itself
  through its own pipes (up to 19 of 46 syscalls per Call at low load),
  TLS read-ahead is off, and per-pass table scans cost 5-14%.
- **Not bottlenecks at this scale:** `ServerRuntime.mu` (H6), malloc (under
  1.5% everywhere), payload copies, and the epoll pattern at saturation.
- **Surprises:** cross-CCD placement costs 33% of loopback throughput. Same-VM Call
  throughput regressed 43% between cce069b4 (the WP11 record) and the
  measured tree (494k to 282k/s on one domain, on the server/VM side). It
  was the benchmark's clock read, not the Call path, and is fixed: see
  [Same-VM regression: cause and fix](#same-vm-regression-cause-and-fix).
  The inbox `take` probes up to 256 channel slots per message.

## Plan (written before measuring)

Question: where does one `gogo-server` (peer mode) stop gaining
throughput as domains, connections and cores are added, and which thread,
lock or protocol step saturates first?

### Hypotheses

- **H1, one I/O thread.** Every remote message crosses `gogo-io`. Network
  throughput stops growing once that thread reaches one core, whatever the
  number of domains or client processes, and the server's domains then stay
  partly idle.
- **H2, per-message I/O cost is protocol-driven.** The I/O thread's cost
  per Call comes mostly from the number of frames per Call (demand-driven
  credit: request, grant and data, in both directions) and from per-frame
  crypto, syscalls and wake-ups, not from payload bytes.
- **H3, bridge lock.** `ServerPeerBridge.mu` serializes cross-domain
  traffic inside one process. Throughput flattens or falls as domain pairs
  are added, and lock wait grows.
- **H4, O(table) work under the lock.** Route lookups (`route_slot`) and
  I/O-pass scans walk whole tables whose size grows with domains² and
  configured peers. The cost per message and the lock hold time therefore
  grow with the configuration, not with the traffic.
- **H5, wake-ups.** Each cross-thread hand-off costs a pipe write, a
  `poll`/`epoll_wait` return and a context switch. For cross-domain and
  network traffic, syscalls and switches per message dominate the worker
  cost, not instructions.
- **H6, process-wide runtime lock.** Every domain takes `ServerRuntime.mu`
  after every `gogo_step` to publish statistics. That limits even
  independent domains at high counts.
- **H7, the rest is small.** The allocator, GC, false sharing and the epoll
  interest pattern each cost under 5% and do not limit scaling.

### Workloads

All runs are on the workstation (below), with 64-byte payloads unless noted, in
closed loop (one Call in flight per client Actor), sweeping 1, 2, 4, 8 and 16:

| name | what | varies |
|---|---|---|
| `self-wN-c4` | N domains, each Calls its own echo Actors (no cross-domain traffic) | domains |
| `local-pN-c1`, `-c16` | one process, N client and N server domains, client domain i calls server domain i | domain pairs, Calls in flight (1 or 16 per client domain) |
| `local-pN-send8` | as above, 4 Actors per client domain, rounds of 8 Sends + 1 Call | Send vs Call |
| `loop-{tls,hmac}-wN-c16`, `loop-tls-wN-c1` | two processes over 127.0.0.1 (one connection), N client and N server domains | domains per process (few connections) |
| `loop-tls-wN-send8` | as above, Send rounds | Send vs Call over the network |
| `fanin-tls-wN-c16` | one server process with N domains, N client processes with one domain each (N connections) | connections; separates the server's I/O thread from the load generator's |
| `local-p4-c16-sS`, `loop-tls-w4-c16-sS` | S = 64, 1024, 3800 bytes | message size |
| route-table sweep | `local-p1-c1`, `local-p4-c16`, `loop-tls-w1-c1`, `loop-tls-w4-c16` with 0, 15 and 63 extra (unreachable) static peers | table sizes only |
| added during the run: independent pairs | 2 and 4 client/server process pairs at once, and 1 process with 4 pairs vs 2 processes with 2 | headroom of more I/O owners and of a split lock |
| added during the run: placement | client and server on one CCD vs on two | L3 locality |

This pass does not repeat cross-host LAN runs. The earlier record measured
LAN only over Wi-Fi (RTT 5-47 ms), so those numbers describe the link, not
the runtime. See "Not measured".

### Metrics and how each hypothesis is decided

- Throughput (completed messages/s) and p50/p99 from the fixture histogram.
- Per-thread CPU from `/proc/PID/task/*/schedstat` and context switches
  from `/proc/PID/task/*/status`, recorded in every run.
- `perf stat --per-thread`: cycles, instructions, LLC and L1d misses, and
  syscalls (`raw_syscalls:sys_enter`) per message, per thread class.
- `perf trace -s`: the syscall mix per thread.
- `perf record`: self time per thread, folded into cost categories, and
  DWARF call graphs for selected syscalls.
- `mutexprof` (a new LD_PRELOAD tool): per mutex and calling site,
  acquisitions per message, contended share, and wait and hold time.
- bpftrace on `futex` waits, as a kernel-side cross-check.
  `perf lock contention -b` is not built into this perf.

Decision rules:

- H1 holds if the server `gogo-io` stays at 0.95 core or more while
  throughput is flat across N, and fan-in does not raise it.
- H2 holds if there are about 3 frames per Call in each direction and the
  per-frame cost explains the I/O thread's cycles.
- H3 holds if local throughput flattens or falls with N while `bridge.mu`
  wait grows and the workers are not CPU-bound on VM work.
- H4 holds if per-message cost rises with table size at constant traffic.
- H5 holds if syscalls and switches per message account for most worker
  cycles.
- H6 holds if `runtime.mu` contention is visible in `self`.
- H7 holds if no such item exceeds 5% of samples.

## Environment

| | |
|---|---|
| Host | workstation: AMD Ryzen 9 9950X, 16 cores / 32 threads, **two CCDs** (L3 groups CPUs 0-7,16-23 and 8-15,24-31), SMT siblings n and n+16 |
| OS | Ubuntu 24.04, Linux 6.17.0, `perf_event_paranoid` 4 (perf ran through `sudo -n`; no system setting was changed) |
| Toolchain | gcc 13.3 (`-O2 -g`, no frame pointers), OpenSSL 3.0.13, Go 1.27.1 |
| Tree | b2ca3baa plus the measurement tooling of this commit (no runtime change); A/B against cce069b4 where stated |
| Load | load average 0.1-1.5 before runs; other services (inference servers, metrics) used about 0.2 core |
| CPUs used | 2-15 and 18-31 (14 cores, 28 threads). CPUs 0, 1, 16 and 17 were left to other services. Default split: server process `2-9,18-25` (8 cores), client processes `10-15,26-31` (6 cores), single-process cases `2-15,18-31` |

The default split puts the server mostly on CCD0 and the clients on CCD1,
so network numbers in the sweep include cross-CCD traffic. The placement
section shows that this costs about 33% of loopback throughput. Relative
findings (which thread saturates, how things scale) are the same on one CCD.

Windows are 3 s after 1 s warm-up (plain sweep, 2 repetitions, medians),
or 2 s for probed runs (1 repetition). Probes add overhead. Throughput is
taken from unprobed runs, and probed runs supply shares and per-message
counts.

## Scaling sweep

Unprobed runs, medians of two. "I/O" and "workers" are cores busy in the
window; for `local` and `self` they are those of the single process.
For loopback and fan-in, the first pair of columns is the server process
and the second the client side (all client processes summed).

| case | ops/s | p50 us | p99 us | CPU us/op | server I/O | server workers | client I/O | client workers |
|---|--:|--:|--:|--:|--:|--:|--:|--:|
| self-w1-c4 | 281744 | 13 | 15 | 3.6 | - | 1.00 | | |
| self-w2-c4 | 558515 | 13 | 15 | 3.6 | - | 2.00 | | |
| self-w4-c4 | 1102449 | 13 | 15 | 3.6 | - | 4.00 | | |
| self-w8-c4 | 2102597 | 14 | 16 | 3.8 | - | 7.99 | | |
| self-w16-c4 | 3614753 | 14 | 27 | 4.5 | - | 15.97 | | |
| local-p1-c16 | 143430 | 111 | 151 | 11.5 | 0.00 | 1.62 | | |
| local-p2-c16 | **181696** | 167 | 303 | 15.5 | 0.00 | 2.80 | | |
| local-p4-c16 | 140169 | 479 | 735 | 44.2 | 0.00 | 6.03 | | |
| local-p8-c16 | 100691 | 1279 | 1727 | 140.6 | 0.01 | 14.13 | | |
| local-p16-c16 | 60720 | 4607 | 6399 | 165.9 | 0.01 | 9.62 | | |
| local-p1-c1 | 93507 | 9 | 14 | 13.1 | 0.00 | 1.22 | | |
| local-p2-c1 | 128639 | 14 | 27 | 17.6 | 0.00 | 2.24 | | |
| local-p4-c1 | 115965 | 33 | 67 | 34.7 | 0.00 | 3.89 | | |
| local-p8-c1 | 80300 | 99 | 167 | 100.8 | 0.00 | 7.99 | | |
| local-p16-c1 | 51800 | 335 | 543 | 257.9 | 0.01 | 12.56 | | |
| local-p1-send8 | 345846 | 103 | 143 | 4.4 | 0.00 | 1.51 | | |
| local-p2-send8 | **364830** | 191 | 351 | 7.3 | 0.00 | 2.66 | | |
| local-p4-send8 | 244677 | 639 | 863 | 24.7 | 0.00 | 5.98 | | |
| local-p8-send8 | 181600 | 1599 | 1983 | 78.3 | 0.01 | 14.16 | | |
| local-p16-send8 | 107163 | 5631 | 7167 | 101.9 | 0.01 | 10.60 | | |
| loop-tls-w1-c16 | 53030 | 303 | 415 | 48.0 | 0.97 | 0.19 | 0.97 | 0.40 |
| loop-tls-w2-c16 | 56631 | 575 | 703 | 48.1 | 0.97 | 0.27 | 0.99 | 0.48 |
| loop-tls-w4-c16 | 57310 | 1151 | 1343 | 52.1 | 0.96 | 0.43 | 0.98 | 0.60 |
| loop-tls-w8-c16 | 56438 | 2303 | 2687 | 59.6 | 0.96 | 0.58 | 0.97 | 0.82 |
| loop-tls-w16-c16 | 47703 | 5631 | 7423 | 72.6 | 0.94 | 0.69 | 0.96 | 0.81 |
| loop-hmac-w1-c16 | 43435 | 383 | 495 | 59.0 | 0.98 | 0.19 | 0.99 | 0.36 |
| loop-hmac-w4-c16 | 40752 | 1663 | 2047 | 65.9 | 0.90 | 0.24 | 0.99 | 0.51 |
| loop-hmac-w16-c16 | 38516 | 6911 | 7679 | 72.8 | 0.94 | 0.29 | 0.98 | 0.58 |
| loop-tls-w1-c1 | 10553 | 95 | 123 | 118.8 | 0.49 | 0.04 | 0.58 | 0.11 |
| loop-tls-w2-c1 | 20497 | 95 | 123 | 99.7 | 0.89 | 0.09 | 0.87 | 0.18 |
| loop-tls-w4-c1 | 28199 | 143 | 175 | 83.9 | 0.96 | 0.16 | 0.96 | 0.28 |
| loop-tls-w8-c1 | 34485 | 231 | 303 | 76.0 | 0.98 | 0.25 | 0.99 | 0.39 |
| loop-tls-w16-c1 | 38018 | 431 | 575 | 78.7 | 0.96 | 0.48 | 0.97 | 0.53 |
| loop-tls-w1-send8 | 76401 | 479 | 543 | 30.2 | 0.96 | 0.26 | 1.00 | 0.09 |
| loop-tls-w4-send8 | 95488 | 1535 | 1727 | 28.1 | 0.97 | 0.53 | 0.99 | 0.18 |
| loop-tls-w8-send8 | 100710 | 3071 | 3455 | 29.7 | 0.98 | 0.77 | 0.98 | 0.21 |
| loop-tls-w16-send8 | 107448 | 6143 | 6911 | 37.5 | 0.95 | 1.52 | 0.91 | 0.39 |
| fanin-tls-w1-c16 | 53811 | 303 | 399 | 47.6 | 0.97 | 0.19 | 0.97 | 0.40 |
| fanin-tls-w2-c16 | 50662 | 671 | 735 | 61.3 | 0.97 | 0.26 | 1.40 | 0.47 |
| fanin-tls-w4-c16 | 49133 | 1343 | 1471 | 65.7 | 0.97 | 0.40 | 1.40 | 0.45 |
| fanin-tls-w8-c16 | 49757 | 2687 | 2815 | 70.4 | 0.97 | 0.58 | 1.46 | 0.48 |
| fanin-tls-w16-c16 | 49631 | 5375 | 5887 | 79.6 | 0.95 | 0.87 | 1.57 | 0.56 |
| local-p4-c16-s1024 | 126552 | 543 | 1279 | 45.7 | 0.00 | 5.23 | | |
| local-p4-c16-s3800 | 125316 | 543 | 767 | 51.2 | 0.00 | 6.31 | | |
| loop-tls-w4-c16-s1024 | 56362 | 1215 | 1471 | 53.4 | 0.97 | 0.42 | 0.98 | 0.61 |
| loop-tls-w4-c16-s3800 | 53979 | 1279 | 1599 | 55.3 | 0.97 | 0.42 | 0.98 | 0.58 |

In `send8` cases "ops" are messages (8 Sends plus the Call of each round),
and latency is per round. The network `send8` rows were run with
`--limit bridge-tx-items=4096 --limit bridge-tx-bytes=32m --limit
domain-rx-items=1024 --limit domain-rx-bytes=8m`. With the default
256-item `bridge.tx`, 8 domains x 4 Actors x 9 frames exceeds the queue
and the session is fenced (failures in w8, `remote actor unreachable` at
w16), which is the documented fail-close limit.
`fanin-tls-w16-c16` failed one of its two repetitions on a peerbench bug
(two peers got the same port), fixed in this commit. Its row is the other
repetition.

Where each curve flattens:

| workload | flattens at | saturated resource |
|---|---|---|
| independent domains (`self`) | does not: 12.8x at 16 (E = 0.80) | cores |
| cross-domain Call/Send (`local`) | 2 pairs (4 domains), then **falls** (-67% at 16 pairs) | `bridge.mu` plus the kernel futex bucket (below) |
| loopback, 16 Calls per client domain | already at 1 domain | server and client `gogo-io` at 1 core |
| loopback, 1 Call per client domain | grows until about 4 domains (I/O at 0.96), then slowly | `gogo-io` |
| fan-in, 1..16 connections | already at 1 connection, then about 8% lower | server `gogo-io` |
| network Send rounds | 4 domains (about 100k messages/s) | `gogo-io` |

## Hypotheses: verdicts

### H1, one I/O thread: **confirmed**

- The server `gogo-io` thread is at 0.90-0.98 core in every network row
  that has more than one Call in flight. Server workers use 0.2-0.9 core,
  so the domains are mostly idle.
- Fan-in does not help. With 16 client processes (16 connections, each
  client I/O thread at about 0.1 core), the server gives 49.6k Calls/s,
  against 53.8k with one connection.
- Throughput comes back when the I/O path is duplicated (independent
  process pairs, at the same time, on the same host):

  | experiment | per pair (Calls/s) | aggregate | vs one |
  |---|--:|--:|--:|
  | loop-tls-w4-c16, 1 pair (cross-CCD) | 60.3k | 60.3k | 1.0x |
  | loop-tls-w4-c16, 2 pairs at once (cross-CCD) | 59.3k, 60.9k | 120.2k | 2.0x |
  | loop-tls-w2-c16, 1 pair (one CCD, 3 cores) | 70.5k | 70.5k | 1.0x |
  | loop-tls-w2-c16, 4 pairs at once (3 cores each) | 65.2-67.5k | 266.5k | 3.8x |
  | loop-tls-w8-c16, one process pair, 8 server domains (12 cores) | 57.6k | 57.6k | (4.6x less than 4 pairs) |

  The kernel loopback path and shared caches leave about 5% per pair at 4
  pairs. The single owner is the limit, not the host.

### H2, protocol-driven per-message cost: **confirmed (frames and syscalls, not bytes)**

- Frames: with Calls, both processes together receive 2.53 wire frames per
  data frame (loop-tls-w4-c16: `rx_frames` 591k + 579k against 2 x 231k
  data frames counted by `credit_requests`, process lifetime). That is 1.5
  credit frames (request, grant) per data frame, as in the earlier record.
- **Back-to-back Sends do not amortize credit.** In Send rounds (8 Sends,
  then a Call, to one remote Actor), the ratio is 2.81 wire frames per
  data frame (801k + 384k received against 380k + 42k data frames). Credit
  is requested and granted per frame even when a burst is queued. In
  `outgoing()`, each pass requests only what is queued at that moment and
  sends at most one frame per flow, and a flow whose queue empties is
  freed without keeping credit. The data-frame rate
  is the same in both modes: about 110k/s for Send rounds (100-107k
  messages/s) and 114k/s for Calls (57k/s x 2). The I/O thread's cost
  follows wire frames. A standing credit window (fewer than 1 wire frame
  per data frame for credit) would remove about 60% of the frames. Credit
  frames carry 8 bytes and no worker hand-off, so the estimate is 1.3-1.6x
  more I/O-thread throughput, not 2.5x. This was not measured, because it
  needs a code change.
- Bytes do not matter. Going from 64 B to 3.8 KB costs 8% of loopback
  throughput (58.9k to 54.0k for `loop-tls-w4-c16-s64` vs `-s3800`) and 5
  kcycles per Call on the I/O thread (90 to 95).
- Credit also costs latency: with one Call in flight p50 is 83-95 us for
  three round trips.
- The I/O thread's cost by category (`perf record`, server, self time):

  | category | loop-tls-w1-c16 | loop-tls-w16-c16 | loop-hmac-w4-c16 | fanin-tls-w16-c16 | loop-tls-w1-c1 |
  |---|--:|--:|--:|--:|--:|
  | kernel TCP/IP and netfilter (loopback: includes the receiver's softirq) | 36.4 | 35.5 | 25.8 | 34.1 | 25.8 |
  | kernel syscall entry/exit, time | 13.9 | 11.2 | 10.7 | 11.6 | 10.9 |
  | TLS/HMAC crypto | 11.7 | 13.1 | **33.2** | 14.2 | 7.4 |
  | bridge scans and checks (`run_io`, `terminals`, `flows_clean`, `credits`, ...) | 4.9 | 9.8 | 4.1 | 5.5 | **13.7** |
  | user mutex lock/unlock | 4.4 | 3.2 | 2.8 | 6.2 | 9.0 |
  | kernel futex | 3.8 | 5.9 | 2.5 | 6.2 | - |
  | peer mux, network, reactor | 3.1 | 1.5 | 1.5 | 1.7 | 7.2 |
  | inbox, queues, budget | 3.1 | 1.1 | 1.4 | 1.0 | 1.8 |
  | kernel epoll/poll/pipe | 2.4 | 1.5 | 1.2 | 2.8 | 4.8 |
  | malloc/free | 1.3 | 1.5 | 0.6 | 1.5 | 0.5 |
  | memcpy | 0.2 | 0.2 | 5.2 | 0.3 | 0.1 |
  | kernel other, other user code | 13.3 | 14.0 | 10.2 | 12.7 | 15.1 |

  The HMAC top frame is the portable SHA-256 `block` at 29.5% of the I/O
  thread: HMAC is 18-32% slower than TLS at every W.

- `perf stat`, server I/O thread, per Call: 90-108 kcycles for TLS and
  125-127 kcycles for HMAC (about 17-20 us at 5.4 GHz), IPC 1.4-2.0, and
  12-17 syscalls. With one Call in flight: 256 kcycles, 46 syscalls and 4
  context switches per Call.
- Syscalls of the server I/O thread per Call (`perf trace -s`; tracing
  slows the run, so use the ratios):

  | | sendto | recvfrom | write | read | futex | epoll_wait | epoll_ctl |
  |---|--:|--:|--:|--:|--:|--:|--:|
  | loop-tls-w4-c16 | 1.9 | 4.4 | 1.0 | 0.5 | 1.8 | 0.2 | 0.0 |
  | loop-tls-w1-c1 | 2.6 | 7.8 (2.6 EAGAIN) | **9.6** | **9.6** | 0.1 | 6.1 | 5.2 |

  DWARF call graphs of those `write`/`read` calls show that **the I/O
  thread wakes itself.** `finish_rx` publishes into the reactor RX inbox
  and `server_reactor_commit` publishes into its TX inbox, and both write
  the wake pipe that the same thread then reads in `server_inbox_ack`.
  Workers are woken from `mux_frame`. These are layers made for a
  cross-thread hand-off that now run on one thread. TLS read-ahead is off
  (`peer_tls_openssl.c`, `SSL_CTX_set_read_ahead(..., 0)`), so OpenSSL
  reads the header and body of each record with separate `recv` calls:
  4.4 `recvfrom` per Call against about 2.6 received frames.

### H3, bridge lock: **confirmed, and worse than "flattens"**

`mutexprof`, single process, 2 s window. "acq/Call" counts all
`bridge.mu` acquisitions per completed Call. "held" is the share of
wall time the lock was held. "waiting" is the average number of threads
blocked on it.

| case | Calls/s (profiled) | acq/Call | of which `ready()` | contended | mean hold ns | held | waiting |
|---|--:|--:|--:|--:|--:|--:|--:|
| local-p1-c16 | 118k | 21.7 | 10.9 | 12.7% | 155 | 40% | 0.36 |
| local-p2-c16 | 140k | 20.4 | 10.9 | 35.3% | 139 | 40% | 1.7 |
| local-p4-c16 | 112k | 19.8 | 10.9 | 55.2% | 174 | 39% | 4.9 |
| local-p8-c16 | 80k | 19.4 | 10.8 | 58.0% | 235 | 36% | 9.4 |
| local-p16-c16 | 52k | 19.5 | 10.7 | 54.6% | 459 | 46% | 28.2 |

- Per Call there are 2 frames. Per frame: `ready()` 5.5 times (codec
  admission calls it for every PID in the message, and `route_of` for every
  lookup), `reserve` once, `publish` once, and `server_peer_bridge_drain`
  twice per received message (validity check and pending count), plus
  `watches_drain` and the drain tail once per batch.
- The lock is held only 36-46% of the time, yet throughput falls. Hand-off
  dominates. bpftrace (local-p8-c16): 3.7M `futex` waits in 2 s on the one
  address, which is about 18 per Call, nearly one per acquisition. Each
  worker spends about 0.8 s of 2 s blocked. `perf record -g` puts **72% of
  all process cycles in `native_queued_spin_lock_slowpath` under
  `futex_wait_setup` → `futex_q_lock`**: every waiter and waker serializes
  on the kernel's hash-bucket spinlock for that single futex. This is why
  CPU per Call goes from 11.5 us (1 pair) to 141-166 us (8-16 pairs) while
  throughput falls.
- `perf stat`, workers, per Call:

  | case | ctx switches | syscalls | kcycles | IPC | LLC misses |
  |---|--:|--:|--:|--:|--:|
  | local-p1-c16 | 1.65 | 12.9 | 62 | 3.14 | 133 |
  | local-p2-c16 | 2.41 | 17.2 | 75 | 2.71 | 189 |
  | local-p4-c16 | 5.66 | 28.1 | 202 | 1.23 | 498 |
  | local-p8-c16 | 8.70 | 36.0 | 661 | 0.49 | 975 |
  | local-p16-c16 | 17.1 | 47.5 | 1005 | 0.48 | 2706 |

- Splitting the lock gives the work back. One process with 4 pairs runs
  132k Calls/s; two processes with 2 pairs each, at the same time, run
  166k + 177k = 343k (2.6x).

### H4, O(table) work: **confirmed, the largest single factor when peers are configured**

The route table has `capacity = 64 x max(configured peers, 1) + D x (D-1)`
slots (64 = 32 domain IDs x 2 per peer; D = local domains). Discovery sizes
it from `max-peers`, 64 by default, which gives 4096 network slots.

- `route_slot()` (under `bridge.mu`, in `ready`, `reserve` and `publish`)
  scans every slot, calling `current()` on each. Mean `ready()` hold time
  grows from 115 ns (66 slots) to 245 ns (304) and 515 ns (1056) in the
  table above.
- `terminals()` runs on every I/O pass and takes and releases `bridge.mu`
  once per network slot: 64 lock pairs per pass with one peer. That is 66
  acquisitions per Call in loop-tls-w1-c16 and 76 per Call in
  fanin-tls-w16-c16 (16 peers, 1024 slots per pass). `run_io` also walks
  `FLOW_SLOTS` egress slots and `count x FLOW_SLOTS` ingress slots for its
  statistics snapshot, and every peer for names.
- Sweep with N unreachable static peers (`-extra-peers N`, nothing else
  changed, 2 repetitions, medians):

  | case | N = 0 | N = 15 | N = 63 | slowdown at 63 |
  |---|--:|--:|--:|--:|
  | local-p1-c1 (66 → 962 → 4034 slots) | 92.9k | 36.5k | 11.3k | 8.2x |
  | local-p4-c16 | 145.1k | 40.9k | 13.1k | 11.1x |
  | loop-tls-w1-c1 | 11.9k | 7.6k | 3.3k | 3.6x |
  | loop-tls-w4-c16 | 59.2k | 52.4k | 39.7k | 1.5x |

  Profile at N = 63: local-p1-c1 workers spend **64% in `current()` and
  21% in `route_slot()`**, and the loopback server I/O thread spends 67% in
  `pthread_mutex_lock`/`unlock` and 16% in `run_io` (the per-slot passes).
  Reconnect attempts to the absent peers back off to 30 s and do not show
  in the profile.

### H5, wake-ups: **confirmed for cross-thread paths; dominated by the lock at scale**

- local-p1-c16 (no lock contention): per Call 1.65 context switches and
  12.9 syscalls (traced: futex 4.5, and write, poll and read 0.45 each
  per Call; the two workers already contend at one pair). Kernel syscall, scheduler, epoll and futex categories are 22% of
  worker cycles, and VM interpretation and codec are 29%.
- Network workers: 0.7-4.1 switches and 6.7-22 syscalls per Call. Kernel
  categories are 48-68% of worker samples (loop-tls-w1-c16: syscall 18%,
  scheduler 10%, poll/pipe 6%, futex 5%).
- The single-thread self-wake on the I/O thread is the same pattern with
  no second thread involved (see H2).

### H6, process-wide runtime lock: **refuted at 16 domains**

`self-w16-c4`: `ServerRuntime.mu` has 8.5% of acquisitions contended,
but the total wait is 0.12 s over 32 thread-seconds (0.4%). `self` scales
12.8x at 16 domains, and its workers are 97% in VM code
(`interp_run` 62%; `h_config`/printf from the fixture's clock reads are
about 4%).

### H7, the rest is small: **mostly confirmed, with one exception**

- malloc/free: at most 1.5% of any thread class in any profile.
- memcpy: 0.2-1.3%, except 5.2% of the HMAC I/O thread, which copies the
  payload while computing the MAC.
- GC: not visible separately (inside "VM interpreter"). At most 2.4% of
  worker samples outside `interp_run` in the network cases.
- epoll pattern: 5.2 `epoll_ctl` (WRITE interest toggles) and 6.1
  `epoll_wait` per Call with one Call in flight, but about 0 and 0.2 at
  saturation. It costs latency at low load, not peak throughput.
- False sharing: not measured directly (no `perf c2c` on this AMD host). The
  LLC misses per Call that grow 20x from 1 to 16 pairs follow the contended
  lock and futex bucket. No evidence of other shared lines.
- **Exception: the kernel futex hash-bucket spinlock** (H3) is the largest
  single cost in the contended regime, and it is invisible in user-space
  profiles.

## Ranked bottlenecks

Headroom estimates are for the measured workloads on this host.

1. **`bridge.mu` on the cross-domain path (local).** Evidence: H3. Local
   throughput peaks at 4 domains and falls 67% by 32. There are about 20
   acquisitions per Call, and 72% of cycles go to the futex bucket at 8
   pairs. Headroom: splitting over two processes already gives 2.6x at 4
   pairs. Without a shared lock, the per-pair cost at one pair (11.5 us CPU
   per Call, 143k/s) would scale like `self`, which is about 8x at 8 pairs
   and 13x at 16. That is **roughly 8-20x over today's 8-16 pair numbers**
   (100k / 61k → about 1M Calls/s), bounded by cores.
2. **O(table) scans tied to configured peers.** Evidence: H4. Every
   deployment that uses discovery has a 4096-slot network table and pays
   for it. Headroom: **8-11x** for local Calls and 1.5-3.6x for loopback
   with 63 peers configured. Without extra peers the scans are still 5-14%
   of the I/O thread and part of every `ready()` hold.
3. **One I/O thread per process (network).** Evidence: H1. It is at 1
   core in all network cases and flat across 1-16 domains and 1-16
   connections. Headroom: with independent owners, **2.0x at 2 and 3.8x at
   4**. The limit then moves to the kernel loopback and TCP stack (26-36%
   of each owner's time) and to the bridge lock, which the I/O thread also
   takes.
4. **Wire frames per data frame (demand-driven credit).** Evidence: H2.
   There are 2.5-2.8 wire frames per data frame for Calls and for bursts
   of Sends alike, and the I/O thread's cost follows wire frames. Credit also
   triples round trips (p50 83-95 us with one Call in flight). Headroom:
   an estimated 1.3-1.6x of I/O-thread throughput from a standing credit
   window (not measured), plus most of the low-load latency.
5. **Per-frame syscall overhead on the I/O thread.** Evidence: H2. That is
   90-127 kcycles per Call, 12-17 syscalls at saturation and 46 at one in
   flight. It includes self-wake pipe pairs (1.5 of 12 syscalls at
   saturation, 19 of 46 at low load), 2 `recv` per TLS record and software
   HMAC (33%). Headroom: removing the self-wakes and the extra `recv` cuts
   about 15-20% of the syscalls at saturation and about half at low load,
   so roughly 10-15% more throughput and lower latency. mTLS rather than
   HMAC is worth +22-40% (already documented).
6. **Hand-off wake-ups (workers).** Evidence: H5. That is 1.6-2.4 switches
   and 13-17 syscalls per Call between uncontended local domains, and
   0.7-4.1 and 7-22 on network paths. Headroom: worker CPU per message, not
   peak throughput today, because the I/O thread and the lock saturate
   first. It becomes the next limit once 1-3 are removed (22% of
   uncontended worker cycles).
7. **Inbox `take` channel scan.** `server_inbox_take` probes channel slots
   linearly (up to `FLOW_SLOTS` = 256, 64-byte entries) for every message
   it takes, under the inbox mutex (`inbox_posix.c`, `while
   (!in->channels[slot].head)`). That is 9% of worker samples in
   local-p1-c16 and 15% in loop-tls-w1-c16, with a mean hold of 0.8-3 us.
   Headroom: 5-15% of worker CPU.

## Surprises

- **The futex hash-bucket spinlock.** Contended `pthread_mutex` on one
  address burns CPU in the kernel spinlock that protects that futex's hash
  bucket. Throughput falls and CPU rises as domains are added. User-space
  profilers show this only as `__lll_lock_wait`.
- **Configured, unreachable peers slow local traffic 8-11x.** Nothing
  documents this.
- **CCD placement.** Same workload, client and server pinned to one CCD
  vs to two:

  | case | one CCD (CPUs 2-4,18-20 + 5-7,21-23) | one CCD (CCD1) | two CCDs |
  |---|--:|--:|--:|
  | loop-tls-w1-c16 | 78.1k | 73.4k | 54.5k |
  | loop-tls-w4-c16 | 87.2k | 86.7k | 58.5k |
  | local-p2-c16 (one process) | 160.5k | 160.2k | 156.9k |

  Cross-CCD loopback costs about 33%: socket buffers and wake-ups cross the
  Infinity Fabric. A shared CPU set for both processes (`all=2-15,18-31`,
  scheduler placement) gave 76-78k for loop-tls-w1-c16.
  The I/O thread cannot be pinned today (`--cpu` covers domains only). SMT
  siblings were not the cause: physical-cores-only pinning gave the same
  numbers.
- **Same-VM Call regression since the WP11 record.** On the same host
  and with the same pinning, cce069b4 gives `self-w1-c4` 494k/s, while
  this tree gives 282k/s. The cce069b4 fixture image on this tree's
  server gives 293k, so the regression is on the server/VM side, not in the
  fixture. `interp_run` rose from 46% to 58% of samples. Bisected and
  fixed afterwards: the fixture's clock read, see
  [Same-VM regression: cause and fix](#same-vm-regression-cause-and-fix).
  Cross-domain and network paths are within
  noise of cce069b4 (local-w2-c16 145k vs 155k; loop-tls-w1-c16 77k vs
  73k).
- **The I/O thread also contends for `bridge.mu`.** It makes 1.8 futex
  calls per Call in loop-tls-w4-c16, and `bridge.mu` is contended on 19%
  of 42 acquisitions per Call with 16 network domains. A multi-I/O design
  that keeps one bridge lock would move the contention, not remove it.

## What a multi-I/O-thread design must address vs cheap independent fixes

Must be part of the design (structural):

- Socket ownership across N I/O threads (per peer or hashed). Fan-in shows
  that one owner caps the process even with 16 connections, and
  independent owners scale 2.0x/3.8x.
- **`bridge.mu` sharding first or together.** Today the I/O thread takes it
  per frame (`mux_frame`, `mux_credit`, `outgoing`, `outgoing_release`)
  and per slot per pass (`terminals`, `flows_clean`, `credits`). N I/O
  threads on one lock would reproduce the H3 collapse on the network path.
- Per-owner state: `Egress`/`Ingress` credit tables, `credit_blocked`, the
  statistics snapshot and the `bridge.tx` inbox (single consumer today) all
  assume one I/O owner.
- Per-owner active sets instead of whole-table passes. Each owner's pass
  must cost O(its active routes), or N owners multiply the H4 cost.
- Placement: an owner should run on the L3/CCD of the domains and sockets
  it serves (-33% across CCDs), so I/O thread pinning needs a knob.
- Wake protocol between workers and N owners (pipes per inbox today). The
  self-wake pattern must not be multiplied.

Cheap and independent (each local, measurable on its own):

1. `route_slot()`: look up by token slot or a domain index instead of
   scanning `capacity` slots under the lock. Removes H4 from the worker
   path and shortens every `ready`/`reserve`/`publish` hold.
2. Fewer `ready()` calls per frame (5.5 now), for example one transport check
   per encoded message instead of one per PID. That alone cuts `bridge.mu`
   acquisitions about in half.
3. `terminals()` and the `run_io` snapshot loops: iterate active or retiring
   routes (as R1 did for reactor slots) and take the lock once per pass,
   not once per slot.
4. Skip the wake-pipe write when the producer is the consuming thread
   (reactor RX/TX inboxes on `gogo-io`).
5. `server_inbox_take`: keep a ready-channel list or bitmap instead of
   probing 256 slots.
6. TLS read-ahead. This must account for OpenSSL's buffer in
   `tls-connection-bytes`; the current 0 may be deliberate.
7. Drain: one `bridge.mu` acquisition per batch instead of two per message.
8. Bisect the same-VM regression (unrelated to threading). Done: see
   [Same-VM regression: cause and fix](#same-vm-regression-cause-and-fix).

Items 1-3 and 7 shrink lock hold time and count, but the lock stays global.
They should move the local peak beyond 2 pairs, not remove it.

Independent of the I/O threading, but it needs its own design (it changes
reservation and ownership rules, see
[flow control](2026-11-29-peer-flow-control.md)): a standing credit window
per channel, so that bursts and Calls stop paying 1.5-1.8 credit frames per
data frame.

## Same-VM regression: cause and fix

Done after the sweep. The Call path did not regress. The benchmark's own
clock read became about 3.5x dearer.

**Culprit.** 65b271c1 ("server: fixed-width server.clock_us; fixture checks
the read"), on the WP11 perf branch right after the measured cce069b4
(the branch was rebased before its merge, 5bbf4da4, so cce069b4 is not an
ancestor of b2ca3baa). First-parent bisect on macOS (M3 Ultra, threshold
midway): 006be895 358k, 65b271c1 197k, and the later commits tested
(f94b4c33, the merge 5bbf4da4, a3904384, HEAD) 190-197k.

**Cause.** `sys.Config` asks the host for the value's length, then for the
value. To keep the two calls in agreement when the clock gains a digit,
65b271c1 made `server.clock_us` 20 zero-padded digits. The fixture parses
every digit in the interpreter (`n = n*10 + int64(v[i]-'0')`), so a read
went from 7-10 digit steps to 20. `clock_read_ns` (the fixture's own
measurement): 366 ns to 1207 ns on the workstation, 0.5 us to 2.1 us on
macOS. `self-w1-c4` reads the clock twice per Call: 2 x 0.84 us = 1.7 us
more per Call, against a measured rise in CPU per Call from 2.04 to 3.67
us. That is the 43%, and why `interp_run` grew. It also explains why the cce069b4 fixture
image was slow on the new server: the padded value comes from the server.
Real programs never paid it. Only the benchmark fixture and the server fs
test program read `server.clock_us`.

**Fix.** The value is plain decimal again. The length query reads the clock
and holds the reading in the domain, and the value read that follows
returns the held reading, so the two calls still agree (owner thread only,
no VM change). The fixture's check is now "read succeeded and is not
empty". A worker test (`clock_us`) reads the clock 20000 times and checks
the format, that it never fails, and that it never goes back.

Workstation, `taskset -c 2-3,18-19` (another benchmark was running on other
CPUs), each tree's own `peerbench`, 3 runs alternating, medians:

| tree | self-w1-c4 ops/s | CPU us/op | clock_read_ns |
|---|--:|--:|--:|
| cce069b4 (`-matrix full`) | 491k | 2.04 | 371 |
| HEAD 0b6ce4ea | 272k | 3.67 | 1207 |
| HEAD + fix | 460k | 2.17 | 340 |

macOS (M3 Ultra, unpinned): cce069b4 346-358k, HEAD 190k, HEAD + fix
337k.

**The remaining 6% is code layout.** A second first-parent bisect with the
fix applied at every step (5 runs each) moved by 3% at d3786c92, a commit
that only adds a startup check. Built with `-falign-functions=64`, that
commit and its parent are within 1% (455k against 458k), and both lose
3-5% against their default builds. The interpreter's speed shifts by a few
percent with where `interp_run` lands, so this is not a cause to fix.

Not re-measured: `self-w16-c4` (the CPUs were shared) and box-1 (not
available). The box-1 record ran c0035638, which already had the padded
clock, so its same-VM numbers and its 6.0-6.5 us `clock_read_ns` include
the padded parse.

## Docs impact

Statements about server performance and threading, and what these numbers
say about them. No doc was edited. The numbers in them are not wrong for
the builds they were measured on.

| statement | where | verdict |
|---|---|---|
| "One I/O thread carries all sockets ... network throughput does not grow with domains (loopback about 45-75k Calls/s)" | [peer-runtime.md, Known limits](../peer-runtime.md#known-limits); [known-issues.md](../known-issues.md); book [24-servers.md](../book/24-servers.md) ("about 45 to 75 thousand") | confirmed. Also flat with connections (fan-in). The range depends on CCD placement (50-58k across, 78-87k on one CCD). |
| "One bridge lock serializes cross-domain traffic; it falls beyond 4-8 domains" | peer-runtime.md, known-issues.md, book 24-servers.md, [FAQ](../FAQ.md) ("serialized by one lock") | confirmed: the peak is at 4 domains, -67% at 32. Missing: part of the cost scales with the route table, not with traffic. |
| "Work that stays inside its domain scales with the domains: 12.5x at 16" | book 24-servers.md, peer-runtime.md table | confirmed: 12.8x at 16. |
| peer-runtime.md performance table "same-VM Calls, 4 per domain, W=1 / 16: 470k / 6.08M" and "cross-domain Calls, W=2: 154k" | [peer-runtime.md](../peer-runtime.md#performance-on-the-test-hosts) | correct for cce069b4. This tree gives 282k / 3.61M for same-VM, but that was the fixture's clock read (fixed, [below](#same-vm-regression-cause-and-fix)); 143k for cross-domain W=2. With the fix W=1 is 460k on this host, so the row stands. |
| "Credit round trips. A Call on an idle channel costs three network round trips" | peer-runtime.md, known-issues.md | confirmed (2.5 wire frames per data frame). Missing: bursts of Sends do not amortize credit either (2.8 per data frame), and credit frames are about 60% of what the I/O thread processes. |
| `bridge.tx` 256 items "fill" at 16 x 16 concurrent remote Calls | peer-runtime.md, book | confirmed for Send rounds: the default limits fence the session at 8 domains x 4 Actors x 9 frames. |
| design: one I/O thread owns every socket, TLS/HMAC, framing and credit | [design.md](../design.md) | accurate. The I/O thread also wakes itself through its own inboxes (not stated, not wrong). |
| not documented anywhere | - | the cost of configured peers (`peer=` lines or discovery `max-peers`, default 64) on every message: 8-11x for local Calls at 63 peers. Belongs in known issues and the capacity docs once the design decides whether to fix it. |

## Tooling added

All of it is measurement-only. No runtime source changed.

- `tools/peerbench`:
  - `-matrix scale`: this sweep.
  - topology `fanin`: one server process and N client processes, each
    client knowing only the server.
  - mode `send`: Send rounds, with fixture `bench.mode=send` and
    `bench.batch`.
  - `-cpus 'server=LIST;client=LIST;a=LIST;all=LIST'`: taskset per process.
  - `-args`: extra `gogo-server` arguments.
  - `-extra-peers N`: unreachable static peers.
  - `-size`.
  - `-env`: environment for `gogo-server`, with `{name}`, `{case}` and
    `{rep}`.
  - `-probe CMD`: a command run per process during the window, with
    `{pid}`, `{name}`, `{case}`, `{rep}`, `{ms}` and `{sec}`; output goes to
    `-probe-dir`.
  - per-thread context switches (`thread_ctxsw`) and CPU lists in every
    record.
  - a fix so that two peers of one case never get the same port.
  - added with phase 3: `-io-threads K` and `-server-args` (the measured
    process only: `--io-threads` and, for example, per-shard `--io-cpu`
    lists); the thread summary counts every `gogo-io*` thread as `io` and
    the busiest as `io_max`. `tools/peersoak -io-threads K` runs the soak
    with K I/O threads per node.
- `tools/peerbench/probe.sh MODE PID SEC [BASE]`. Modes:
  - `stat`: `perf stat --per-thread`.
  - `trace`: `perf trace -s`.
  - `record`: `perf record` with self time per thread.
  - `graph`: DWARF call graphs.
  - `lock`: bpftrace futex waits per thread and address.
  - `offcpu`: `offcputime-bpfcc`.
  - `mutex`: mutexprof reset and dump.
- `tools/peerbench/mutexprof/` (`make mutexprof` →
  `build/mutexprof.so`): an LD_PRELOAD profiler of `pthread_mutex_*` and
  `pthread_cond_*` waits. It records, per mutex and calling site,
  acquisitions, contended acquisitions, wait time and hold time. It is
  controlled by touching `$MUTEXPROF_DIR/reset` and `dump`.
  `report.py BINARY DUMP [SECONDS [MESSAGES]]` symbolizes the output with
  `addr2line`. Its overhead is about 40-60 ns per lock pair, plus OpenSSL's
  own locks on TLS paths (loop-tls-w1-c16 ran at 36k instead of 53k).
- `tools/peerbench/statsum.py`: per-thread-class costs per operation from
  JSONL and `stat` probes.
- `tools/peerbench/perftop.py [--cat] PERF.DATA`: top self-time symbols or
  cost categories per thread class.

Raw results:

- `docs/benchmarks/2026-12-02-scaling-sweep.jsonl`: the plain sweep and
  the Send reruns.
- `docs/benchmarks/2026-12-02-scaling-probes.jsonl`: the `stat` and
  `mutex` probed runs. Probe files themselves are not kept.
- `docs/benchmarks/2026-12-02-scaling-experiments.jsonl`: extra-peers,
  pairs, quad, placement and the cce069b4 A/B. The `set` field names the
  experiment.

## Reproduce

On a Linux host with perf, bpftrace and passwordless `sudo -n` for them.
Never change `perf_event_paranoid` on a shared host.

```sh
export GOTOOLCHAIN=go1.27.1
make peer-bench mutexprof
go build -o build/peerbench ./tools/peerbench
CPUS='server=2-9,18-25;client=10-15,26-31;a=2-15,18-31'

# plain sweep (and Send with raised queue limits)
build/peerbench -matrix scale -reps 2 -ms 3000 -warm 1000 -cpus "$CPUS" -out build/scale.jsonl
build/peerbench -matrix scale -only 'loop-tls-w1-send8$,loop-tls-w4-send8$,loop-tls-w8-send8$,loop-tls-w16-send8$,local-p8-send8$,local-p16-send8$' \
  -reps 2 -ms 3000 -warm 1000 -cpus "$CPUS" -out build/send.jsonl \
  -args '--limit bridge-tx-items=4096 --limit bridge-tx-bytes=32m --limit domain-rx-items=1024 --limit domain-rx-bytes=8m'

# perf stat per thread -> per-op table
build/peerbench -matrix scale -only 'local-p1-c16$,local-p8-c16$,loop-tls-w4-c16$' -ms 2000 -warm 1000 -cpus "$CPUS" \
  -probe 'tools/peerbench/probe.sh stat {pid} {sec}' -probe-procs a,server,client -probe-dir build/stat -out build/stat.jsonl
tools/peerbench/statsum.py build/stat.jsonl

# profiles: categories and top frames per thread class
build/peerbench -matrix scale -only 'local-p4-c16$,loop-tls-w1-c16$' -ms 2000 -warm 1000 -cpus "$CPUS" \
  -probe 'tools/peerbench/probe.sh record {pid} {sec} build/rec/{case}-{name}' -probe-procs a,server -probe-dir build/rec -out build/rec.jsonl
tools/peerbench/perftop.py --cat build/rec/loop-tls-w1-c16-server.data
tools/peerbench/perftop.py build/rec/local-p4-c16-a.data 15

# mutex profile
build/peerbench -matrix scale -only 'local-p8-c16$' -ms 2000 -warm 1000 -cpus "$CPUS" \
  -env "LD_PRELOAD=$PWD/build/mutexprof.so;MUTEXPROF_DIR=$PWD/build/mp/{case}-{name}" \
  -probe 'tools/peerbench/probe.sh mutex {pid} {sec} build/mp/{case}-{name}' -probe-dir build/mp -out build/mp.jsonl
tools/peerbench/mutexprof/report.py build/gogo-server build/mp/local-p8-c16-a/mutexprof-*[0-9].txt 2 MESSAGES

# futex waits, syscall mix, write/read callers
build/peerbench ... -probe 'tools/peerbench/probe.sh lock {pid} {sec}'
build/peerbench ... -probe 'tools/peerbench/probe.sh trace {pid} {sec}'
build/peerbench -matrix scale -only 'loop-tls-w1-c1$' -cpus "$CPUS" -probe-procs server -probe \
  'tid=$(grep -l gogo-io /proc/{pid}/task/*/comm | head -1 | cut -d/ -f5); sudo -n perf record -e syscalls:sys_enter_write,syscalls:sys_enter_read --call-graph dwarf,8192 -t $tid -o w.data -- sleep 1'

# route table size
for n in 0 15 63; do build/peerbench -matrix scale -only 'local-p1-c1$,local-p4-c16$,loop-tls-w1-c1$,loop-tls-w4-c16$' \
  -reps 2 -ms 2000 -warm 1000 -extra-peers $n -cpus "$CPUS" -out build/peers-$n.jsonl; done

# independent pairs (run the commands of one line concurrently)
build/peerbench -matrix scale -only 'loop-tls-w4-c16$' -cpus 'server=2-5,18-21;client=10-12,26-28' &
build/peerbench -matrix scale -only 'loop-tls-w4-c16$' -cpus 'server=6-9,22-25;client=13-15,29-31'; wait
for k in 0 1 2 3; do a=$((2+3*k)) b=$((3+3*k)) c=$((4+3*k))
  build/peerbench -matrix scale -only 'loop-tls-w2-c16$' -cpus "server=$a,$b,$((a+16)),$((b+16));client=$c,$((c+16))" & done; wait
build/peerbench -matrix scale -only 'local-p2-c16$' -cpus 'a=2-8,18-24' & build/peerbench -matrix scale -only 'local-p2-c16$' -cpus 'a=9-15,25-31'; wait

# placement
for cp in 'server=2-4,18-20;client=5-7,21-23' 'server=2-4,18-20;client=10-12,26-28'; do
  build/peerbench -matrix scale -only 'loop-tls-w1-c16$,loop-tls-w4-c16$' -cpus "$cp"; done
```

The cce069b4 A/B builds that commit in a second tree (`make peer-bench`;
its server binary is `gogopeer`). Run its own `tools/peerbench -matrix full
-only 'self-w1-c4$,local-w2-c16$,loop-tls-w1-c16$'` under `taskset -c
2-15,18-31`, alternating with this tree.

## Not measured

- Cross-host LAN or wired links. Only loopback was used: loopback charges the
  receiver's TCP softirq to the sender, so the kernel share on a NIC
  differs.
- More than 16 domains per process under load, more than 17 processes, and
  real (connected) peer counts above 16. The extra-peers sweep varies only
  the table size.
- `perf c2c`/false sharing (not available on this host), off-CPU stacks (the
  `offcpu` probe exists but was not needed once the futex picture was
  clear), and the GC share separately from the interpreter.
- The macOS/kqueue path.
