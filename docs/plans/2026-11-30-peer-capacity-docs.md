# Peer runtime: capacity review (kernel part), actor cap and final documentation (WP11)

Scope: the remaining part of the work package 11 capacity review (kernel
socket buffers, plus one consolidated capacity table), a CLI option for the
per-domain actor cap, and the final API/configuration/error/metric/migration
documentation. The 24-hour soak result is not part of this record; the
reference page keeps a marked placeholder for it.

## 1. Kernel socket buffers

### Question

The budget tree (`--limit`) charges every host buffer, but the kernel's
socket buffers are outside it. How much can one peer connection hold in
the kernel, what would 256 peers mean, and should `gogopeer` set
`SO_SNDBUF`/`SO_RCVBUF` itself (today it sets only `TCP_NODELAY`,
`SO_REUSEADDR` and, on macOS, `SO_NOSIGPIPE`)?

### OS defaults on the two test hosts

| | Linux 6.17.0 (Ubuntu 24.04.3, workstation) | macOS 15.7.9 (Mac Studio) |
|---|---|---|
| send buffer | `tcp_wmem` = 4096 16384 4194304 | `net.inet.tcp.sendspace` 131072, `autosndbufmax` 4194304 |
| receive buffer | `tcp_rmem` = 4096 131072 33554432 (32 MiB max; 6 MiB on older kernels) | `recvspace` 131072, `autorcvbufmax` 4194304, `doautorcvbuf` 1 |
| explicit setsockopt cap | `rmem_max` = `wmem_max` = 212992 | `kern.ipc.maxsockbuf` 8388608 |
| global | `tcp_mem` = 1512114 2016155 3024228 pages (5.8/7.7/11.5 GiB; host has 123 GiB) | mbuf pool (`nmbclusters` 262144) |

### A plain TCP stream with a stopped reader

Probe (scratch program, not committed): the receiver reads WARM MiB as fast
as it can (to let autotuning grow the buffers), then stops reading; the
sender writes nonblocking until nothing is accepted for 2.5 s. Sender
queue from `SIOCOUTQ`/`SO_NWRITE`, receiver queue from `FIONREAD`.

| Path | Warm-up | Sender queued | Receiver queued | Total |
|---|---|---:|---:|---:|
| macOS loopback | none | 351,788 | 1,424,732 | 1.78 MB |
| macOS loopback | 256 MiB | 4,194,304 | 4,194,304 | 8.39 MB |
| Linux loopback | none | 2,607,104 | 113,152 | 2.72 MB |
| Linux loopback | 256 MiB | 4,189,941 | 459,776 | 4.65 MB |
| Mac → Linux, Wi-Fi LAN | none | 130,320 | 88,328 | 0.22 MB |
| Mac → Linux, Wi-Fi LAN | 128 MiB | 4,192,856 | 13,820,448 (rcvbuf autotuned to 20,055,603) | 18.0 MB |
| Linux → Mac, Wi-Fi LAN | none | 1,213,288 | 428,744 | 1.64 MB |
| Linux → Mac, Wi-Fi LAN | 128 MiB | 4,139,480 | 4,195,208 | 8.33 MB |

These are payload bytes; the kernel's charge (`skmem`) is somewhat larger.
Per direction, so per host and connection, the sysctl worst case is the
send maximum plus the receive maximum: 36 MiB on this Linux kernel, 8 MiB on
macOS. 256 such connections would be about 9 GiB on Linux (bounded first by
`tcp_mem`) and 2 GiB on macOS (bounded by the mbuf pool).

### What gogopeer actually holds

Actor data travels only under wire credit: a sender transmits a data frame
only for a grant, and the receiver grants only after reserving a whole frame
buffer in the destination domain's RX inbox (`domain.N.rx`). Therefore:

- per connection and direction, Actor data in kernel buffers ≤ outstanding
  credit ≤ 16 frames × ≤ 4096 bytes per channel;
- per receiving process, all inbound Actor data in flight (its receive
  queues and every sender's send queue) ≤ Σ over its domains of the RX
  reservations, `domain-rx-items` × ~4.2 KiB ≈ 1.05 MiB per domain by
  default (the item limit binds before the 2 MiB byte limit), independent
  of the number of peers;
- the kernel copy is a second copy of bytes whose host destination is
  already charged.

Measurement (scratch program `kexp`, not committed): process A has N client
domains, each streaming 3.9 KB strings to each of B's N domains in windows
of 12 Sends plus a Call; after 4 s B is `SIGSTOP`ped for 3 s (heartbeat
timeout raised to 30 s) and the A–B connection's queues are sampled
(`netstat` on macOS, `ss -tm` on Linux); then `SIGCONT`, and both stop
cleanly with no fence.

| Host | Channels | B receive queue | A send queue | Total |
|---|---|---:|---:|---:|
| macOS loopback | 4 × 4 = 16 | 113,140 | 0 | 0.11 MB |
| macOS loopback | 8 × 8 = 64 | 968,654 | 227,259 | 1.20 MB |
| Linux loopback | 8 × 8 = 64 | 129,318 (skmem r 157,526) | 1,083,877 (skmem w 1,099,237) | 1.21 MB |

The 8 × 8 runs needed `--limit bridge-tx-items=2048 --limit
bridge-tx-bytes=16m` (64 streams × 12 frames exceed the default 256-item
`bridge.tx`, which fenced the session in a first attempt; see the existing
known issue). A `peerbench` loopback run at 16 × 16 domains with 16 Calls in
flight each (`loop-tls-w16-c16`, 8 s, Linux) peaked at 107 KB in one receive
queue and 31 KB of queued writes.

Not bounded by credit:

- control frames (PING/PONG, credit requests/grants, DOMAIN_STATUS,
  membership DELTA, LEAVE): small, paced, and limited by the `net.tx`
  control headroom before they reach the kernel;
- unauthenticated connections: at most the initial receive buffer each
  (cold measurements: ~0.09-0.11 MB on Linux, up to 0.43 MB on macOS, which
  autotunes without reads), for at most `handshake-ms`; so at most
  `max-pending` (default 64, maximum 256) times that: ~7-28 MB on Linux,
  ~27-110 MB on macOS;
- an authenticated peer that violates credit is fenced as soon as its data
  is read; while RX is paused (`net.rx` full) or the I/O thread is starved,
  the kernel may hold up to the autotuned receive buffer. Authenticated
  peers are cluster members;
- a peer that stops reading holds this side's already-credited data and
  control frames until `heartbeat-timeout-ms` ends the session.

### Decision: no explicit socket buffer sizes

1. Credit already bounds the Actor data per connection far below the
   kernel maxima (1.2 MB measured at 64 busy channels), and in aggregate
   by the receiver's RX reservations rather than by the peer count.
2. On Linux an explicit `SO_RCVBUF` disables receive autotuning and is
   capped by `rmem_max` (208 KiB by default, doubled by the kernel) for an
   unprivileged process: about 200 KiB of window, i.e. ~35 MB/s at 6 ms RTT
   and ~4 MB/s at 50 ms per peer, below what credit allows (16 frames × 4 KiB
   per channel × channels). It would lower throughput without lowering the
   credit bound.
3. The remaining worst cases are bounded by deadlines (`handshake-ms`,
   `heartbeat-timeout-ms`) and by the kernel's own global limits; operators
   who need a hard cap have system-wide knobs (`tcp_rmem`, `tcp_wmem`,
   `tcp_mem`; `autorcvbufmax`, `autosndbufmax`, `kern.ipc.maxsockbuf`).

So no `--limit` key was added and the defaults are unchanged. The
reference documents the bound, the measurements and the knobs, and the
known issue says the budget excludes kernel memory.

### Consolidated capacity table

The proxy/origin/ActorID/channel costs from the 06-W churn record, the
budget record, the diagnostics record, the services/event records and this
measurement are now in one place:
[peer runtime reference, "Capacity and memory costs" and "Kernel socket
buffers"](../peer-runtime.md#capacity-and-memory-costs). Cross-checked
against the code: `server_budget_config_defaults` (limits),
`server_peer_config_parse`/`validate` (config ranges), `SERVER_PEER_DOMAINS`
(32), `SERVER_PEER_LIMIT` (256), `test_peer_churn.c` table
(80/48/16/152/56/72/16/960 B).

## 2. `--max-actors`

`server_domain_defaults` hard-coded `vm.max_actors = 16384`, and the server
sets the field, so the VM never reads the `vm.max_actors` config key.

- `--max-actors N` for `gogoserver` and `gogopeer`, applied to every domain
  (like `--memory-mb`).
- New `server_domain_max_actors(config)`: `65536 - vm.max_ports` (64512 with
  the 1024 ports), at most `gogo_new`'s 0xFFF0; in the compact (`gogoserver`)
  build also at most 61440 (`DIST_SLOT_BASE`): a larger table would turn the
  v1 node port's links off, which is why `gogovm` stops there too.
- `server_runtime_new` refuses a larger `vm.max_actors` (`SERVER_INVALID`);
  the CLI prints the allowed range and exits 2.
- A Spawn past the table ends the spawner with `OutOfMemory` in a compact
  domain and `SystemLimit` in a wide one (observed; existing VM behaviour).
- Cost: 8 B actor-table slot (+16 B wide incarnation/export slot) of VM
  memory per Actor slot; 64,510 waiting Actors in one wide domain peaked at
  11 MB of VM memory.

Tests (each fails without the change: the C group does not compile, the Go
cases expect the new option): `test_worker` group `actor_cap` (ceiling for
v1 and for 8192 ports, refusal at 61441, a table of 8 fills with 6 spawned,
20000 goes past the default with 19998); `TestServerWorkerCLI` (`0`,
`61441` refused; 8 → 6, 20000 → 19998); `TestPeerWorkersCLI` (`0`, `64513`,
`x` refused; 64 → 62, 20000 → 19998 with `SystemLimit`). Test programs got
an `actors` mode.

## 3. Documentation

- New [docs/peer-runtime.md](../peer-runtime.md): model, program API
  (`gogo/peer`, `gogo/node` wide facade, `gogo/resolve`) with errors, what
  programs see per failure, every CLI option, peer config key and `--limit`
  key with defaults and ranges, every `--stats-ms` line and field, signals
  and rebuild, capacity and costs, kernel socket buffers, upgrade/migration,
  tested environment (with a marked 24-hour placeholder) and known limits.
  Linked from PEER_SERVER.md, the book (new section 20.10) and known issues.
- Verified while writing: oversize message ends the sender with `BadMsg`
  (4100 and 9000 bytes; 3900 passes); `peer.Status` of a missing domain is
  `NoConnection` (bridge `status_command`); Call to a dead remote Actor is
  `NoConnection` and Monitor/Link give `NoProc` (multi-host semantics
  transcript).
- Statements that were no longer true, fixed: server README (worker test
  count and macOS status, "peer v2 ... later work packages", "the CLI does
  not expose a restart command", heartbeat/network/mux "macOS pending",
  discovery "Linux only"); dist/peer README (wide profile "must not be
  advertised", shape metadata "future profile", dispatcher "not yet
  installed", "macOS pending CI"); PEER_SERVER.md ("discovery fault testing
  deferred", "exception testing a later step", kernel buffers).
- Known issues: budgets exclude kernel/OpenSSL/stack memory (with the
  measured bound and the system knobs); the tested environment is two
  machines and at most 90-minute soaks until the 24-hour run.

## Verification

macOS 15.7.9 (this machine) and Linux 6.17 (workstation, `/tmp/gogo-capdocs`,
`taskset -c 0-15`, `GOTOOLCHAIN=go1.27.1`), at the final commits.

| Platform | Command | Result |
|---|---|---|
| macOS | `make test` (incl. lint, book, site-check) | pass |
| macOS | `make test-server-workers test-workers-san`, `CC=clang make test-workers-tsan` | pass (13 C groups + Go) |
| macOS | `make test-peer-worker test-peer-server test-peer-server-tls test-peer-worker-san test-peer-server-tls-san`, `CC=clang make test-peer-worker-tsan test-peer-server-tls-tsan` | pass |
| Linux | `make test` | pass (an earlier run caught a gofmt blank line in the peer test program, fixed in the `--max-actors` commit) |
| Linux | the same worker and peer targets incl. `-san` and `CC=clang ... -tsan` | pass |

No `runtime/vm` or MCU source changed (`make vmsize` not affected).

## Not done

- The 24-hour soak result (placeholder in the reference's tested
  environment and in known issues).
- No measurement with 256 peers or 32 domains; the kernel numbers are for
  one connection and the credit bound is derived from the protocol.
- The macOS receive-buffer autotuning without reads (0.43 MB cold) was
  observed, not explained.
