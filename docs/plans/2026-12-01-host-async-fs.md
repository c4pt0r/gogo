# Non-blocking gogo/fs on the server runtime: implementation record

Design: [2026-12-01-host-async-fs-design.md](2026-12-01-host-async-fs-design.md)
(approach B, the decisions of its §10). User guide: book 9.8; contract:
`runtime/server/README.md` ("gogo/fs on server domains"),
`runtime/vfs/vfs.h` ("Non-blocking execution").

## What was built

1. **Parked builtin** (`GOGO_FS_ASYNC`, server builds only). One line in
   the interpreter: a builtin returning `VM_BUILTIN_PARK` leaves `pc` on
   the BUILTIN and returns `RUN_WAIT`, the retry-on-wake of `B_RECEIVE` /
   `B_SLEEP`. B_FS (`runtime/vfs/builtin.c`) keeps a Wait per caller (a
   PID-keyed table outside the Actor struct), makes the owner-side
   decisions with the synchronous code's checks (`vfs_q_*` in `vfs.c`),
   submits a `VfsReq` to a `VfsExecutor`, and on the re-execution builds
   the result on the Actor's heap. `runtime/vfs/exec.c` runs requests on
   any thread against host buffers only. Boards do not define the macro:
   the VM core is 34423 bytes before and after (`make vmsize`; its API
   roots list grew from 72 to 74 because the async code names
   `actor_lookup_live` and `runq_push`, both already linked), and the vfs
   library is 4959 bytes and `VfsState` 324 bytes before and after
   (`make vfssize`).
2. **Server wiring**: `runtime/server/fs.h` / `fs_posix.c` (the executor over
   a blocking-pool client, op `SERVER_FS_OP` with a release hook; `--fs`
   parsing; root checks), `worker_posix.c` (per-domain mounts and VM board,
   a second pool client per incarnation, the `fs` budget node, stats),
   `server_main.c` (`--fs`, `--limit fs-open`, `--limit fs-timeout-ms`,
   `--print-limits` in both binaries, the `server fs` stats line). The pool
   gained a per-op `release` hook run outside its lock. `fs_dir` gained
   positioned reads and an atomic quota count.
3. **Pieces, cancellation, timeout, restart**: 64 KiB pieces for Write,
   WriteAt, ReadFile and WriteFile; reference-counted file handles closed
   by whoever drops the last reference; CLOSING slots; a dead owner's
   queued request skipped; an abandoned WriteFile's temporary removed;
   `fs-timeout-ms` (Timeout, File DEAD/Closed); domain stop/restart without
   waiting for the medium.
4. **Docs, soak, performance**: book 9.8 (with the writer-Actor example
   `docs/book/examples/09-server-writer`), README, PEER_SERVER.md,
   known issues, `lib/fs/fs.gg` comment, a short pointer in
   `docs/peer-runtime.md`; `tools/peersoak -fs`; this record.

## Rulings

- **Ruling: file handles are reference counted; the pool calls a per-op
  release hook outside its lock.** The design says the late completion
  path closes the descriptor. A task can be dropped in several states
  (queued, completed, running, at client close, at pool stop) and only the
  pool knows when its memory goes; a release hook with `ran` gives one
  place to drop the request's reference, and running it outside the pool
  lock keeps a slow `close()` from blocking the pool. — why: one rule
  ("the last reference closes") covers kill, timeout, restart and
  shutdown, and a descriptor number is never reused while a stuck request
  may still use it.
- **Ruling: `SERVER_BLOCKING_MAX_IO` is 64 KiB + 512 bytes.** The design
  keeps the 64 KiB per-task cap and 64 KiB pieces; a piece also needs its
  request header (~270 bytes). The data per request stays 64 KiB; the
  runtime raises the pool's per-task caps to this value only when a domain
  has a mount. — why: "64 KiB pieces" as decided, without halving the
  piece or adding a second copy.
- **Ruling: `pread` for Read and ReadFile pieces; writes keep the file
  position.** The owner keeps Read's offset (as `state[1]` already did)
  and a read request carries it, so a result that no longer fits the
  caller (NoMemory) leaves nothing consumed, as on a board. Write and
  Append use the descriptor's own position: a File's requests never
  overlap (its owner waits for each), so the position is never shared,
  and no owner-side failure can follow a write. — why: the property the
  design wants (no shared position) holds, without a new positioned-write
  backend entry.
- **Ruling: an idle File's Close frees its slot at once.** The design keeps
  a slot CLOSING until its in-flight request returns; a Close with nothing
  in flight now frees the slot immediately and the descriptor closes on a
  pool thread. — why: a board's Close frees the slot, and the golden
  `fs_actor` (crash, then open four files) got TooMany otherwise. A slot
  whose request still runs stays CLOSING, as designed.
- **Ruling: WriteFile claims its target.** Besides the temporary's slot,
  WriteFile holds a pseudo slot on the target for its whole duration, and
  decides the final replace's Busy at the start (same code, `Busy`, as the
  synchronous run gives after writing). — why: between pieces other Actors
  run; the claim keeps the decision true (another writer or a Remove of
  the target is Busy meanwhile). Cost: two slots while it runs.
- **Ruling: `--limit fs-open` and `fs-timeout-ms` are process-wide.** The
  design mentions a per-domain timeout; this version applies one value to
  every domain, like the other `--limit` keys. — why: a per-domain form
  (`--limit ID:...`) can be added without changing the runtime API
  (`ServerRuntimeConfig.fs_open/fs_timeout_ms`).
- **Ruling: a domain's board names exactly its mounts.** gogovm always has
  `/sd` (NotMounted without a card); a server domain has only what `--fs`
  gives, so an image that requires `/sd` is refused at load on a domain
  without it (the golden `fs_errors` is refused there instead of running).
  — why: the design's "image requires a mount" rule.
- **Ruling: an Actor's death is noticed at its completion.** The VM has no
  exit hook for builtins; a waiting Actor that dies is found when its
  request completes (counted `late_dropped`), and a woken one by a sweep
  (every 100 ms while any is woken). A File closed while its request waits
  in the pool queue marks the handle dropped, and the request returns
  without touching the medium; a path call of a dead Actor (Stat, Rename)
  still runs once. FIFO entries of dead Actors are dropped at their turn.
  — why: no VM core change beyond the park.
- **Ruling: ReadFile and ReadDir gather pieces in a host buffer** charged to
  an `fs` budget node (peer runtime; under the process cap), and ReadFile
  refuses (NoMemory) before reading a file the caller could not hold. — why:
  a Bytes cannot live unrooted on the Actor heap between pieces (GC).
- **Ruling: a call's deadline covers the whole call** (all its pieces), not
  each request.
- **Ruling: owner-side queue retry is a 2 ms poll** while the FIFO is not
  empty (and on every completion, `completions + 1` turns). — why: room
  may come back through another domain's completion, which never wakes
  this owner.
- **Ruling: B_FS boxes and unboxes File PIDs** (`pid_box` / `pid_native`)
  in wide VMs. — why: found by comparing the golden programs on gogopeer:
  wide domains had never run gogo/fs (no mounts), and a File's native port
  PID is not a wide language value (Handoff failed). The calls are inline
  no-ops in compact and board builds.
- **Ruling (revised after review): a timed-out request is not
  cancelled.** The caller gets Timeout at the deadline (a new, result-only
  Wait); the call itself is orphaned and keeps its slots, a WriteFile's
  claim on its target and its File's BUSY mark until the request returns,
  so the path rules keep the path Busy meanwhile; a still-queued request
  on a File returns at once (the handle is marked dropped). Then its
  completion releases everything (a File it used becomes DEAD = Closed, a
  WriteFile's temporary is removed by the aborting WFEND). The first
  version cancelled at once and released the claims, so a second
  WriteFile of the path was admitted while the stuck write still ran and
  the late write landed on the file afterwards (review finding 2,
  `async_timeout_keeps_claims`). Likewise a CLOSING slot whose request
  still runs stays Busy for its path (`VFS_LIVE`), only invisible to the
  program (`VFS_OPEN`). — why: a late write must never land on a file
  another writer was admitted to.
- **Ruling (review finding 1): calls carry the caller's incarnation.** A
  Wait is found by PID and checked against a 16-bit tag stored in the
  caller (`Actor.pad16`, unused padding; server builds only, so no layout
  or size change); a new Actor that reuses a dead one's PID (lowest free
  slot, 12-bit generation) has tag 0 and never finds the dead one's call,
  which is orphaned (`async_pid_reuse`). — why: without it the new Actor
  crashed or received the dead Actor's result (a data leak).
- **Ruling (review finding 3): with mounts, `blocking.max_bytes` must hold
  one 64 KiB request** (`server_fs_request_cost`, about 66 KiB); a smaller
  `--blocking-bytes` is refused at startup, since such a request could
  never be admitted and its call would wait forever.
- **Ruling: `peersoak -fs` is opt-in.** — why: the 24 h soak in progress
  and earlier runs stay comparable; turn it on for the next long run.
- **Ruling: several stuck domains can hold every pool thread.** The share
  bounds one domain; two stuck domains with the default 4 threads (share 3)
  can hold all four. Recorded as a known issue (workaround: more threads);
  `--blocking-fs-threads` stays a later work item, as §10.2 says.

Bugs found by the comparison with gogovm and fixed before commit: a
rename's owner-decided flags (a directory with a file open on the mount)
were cleared before sending; the wide-PID gap above.

## Tests

| Target | What |
|---|---|
| `make test-vfs-async` (-san, -tsan) | PID reuse (`async_pid_reuse`), a timed-out stuck WriteFile keeping its claims (`async_timeout_keeps_claims`); the B_FS suite (`test_builtin.c`) again through the pool with identical results; `test_async.c`: park/complete, two Actors in parallel while the VM steps, order, kill while waiting (CLOSING, late, no descriptor left), kill while queued (medium untouched), kill between WriteFile pieces (temporary removed), fs-timeout-ms (Timeout, then Closed), a full pool queuing (never Busy), a budget refusal (NoMemory, nothing allocated, medium untouched), 1 MiB Write/WriteAt/ReadFile/WriteFile (16 pieces; the old file whole until the rename), NoSpace part way (quota), a read-only mount, ReadDir in pieces, the slot table cap, a detach with a stuck request |
| `make test-server-fs` (-san, -tsan) | domains on gated directories: a 2 s stuck medium while the same domain's 10 ms ticker fires >= 150 times and its Call latency stays put; stop and restart under a stuck request; fs-timeout-ms isolation of a stuck domain from another domain's files and lookups (pool share); configuration refusals; Go: the golden fs programs on gogoserver and gogopeer equal gogovm's output (with `--limit fs-open=4`), and the command line |
| `make test-server-blocking` | the release hook (once per task, outside the lock, `ran`) |
| `tools/peersoak -fs` | the filer role (write, Sync, read back, manifest; durability across rebuild, kill -9, restart) |

## Performance

`runtime/server/bench/fs` runs the same loops on gogovm `--fs-root` (calls
on the VM thread) and on a gogoserver domain with `--fs` (each call a pool
round trip). Mean per call over 20000 calls (1000 for the 64 KiB, ReadFile
and WriteFile rows), one Actor; then 8 Actors calling Stat at once. Files
on the local SSD; `actor.Now` timing (ms over the loop):

```sh
make vm server gogo-cmd
build/gogo build runtime/server/bench/fs -o fsbench.ggb
build/gogovm --fs-root /tmp/fb-vm fsbench.ggb
build/gogoserver --domain 1:fsbench.ggb --fs 1:/flash=/tmp/fb-srv   # 0755, owned by you
```

| Call | macOS sync | macOS async | Linux sync | Linux async (4 threads) | Linux async (9 threads) |
|---|---|---|---|---|---|
| `Stat` (64-byte file) | 0.65–0.85 µs | 24 µs | 0.3–0.4 µs | 4.5–4.7 µs | 16–17 µs |
| `File.Size` | 0.3–0.45 µs | 22 µs | 0.15–0.2 µs | 4.3–4.7 µs | 16 µs |
| `File.Read(64)` at the end | 0.35–0.45 µs | 22 µs | 0.15 µs | 4.1–4.4 µs | 13–14 µs |
| `File.Write` 64 bytes | 1.0–1.3 µs | 24–25 µs | 0.2–0.25 µs | 3.5–3.7 µs | 9–16 µs |
| `File.Write` 64 KiB | 9–26 µs | 36–39 µs | 9–11 µs | 13 µs | 21–29 µs |
| `ReadFile` 64 bytes | 8–9 µs | 33 µs | 1 µs | 5 µs | 11–18 µs |
| `WriteFile` 64 bytes (fsync) | 131–134 µs | 210–233 µs | 4.9–5.0 ms | 5.05–5.1 ms | 5.06–5.07 ms |
| 8 Actors × `Stat` | 1.3–1.3 M/s | 42 k/s | 2.0–2.2 M/s | 320–330 k/s | 107–183 k/s |

macOS: Apple M3 Ultra, APFS, gogovm and gogoserver of this tree, two runs.
Linux: the workstation (AMD Ryzen 9 9950X, ext4 on NVMe, 96 % full),
`taskset -c 0-15`, two runs, while an unrelated soak ran on CPUs 24–31.

What it means: WriteFile is three requests (begin, the data, end with
Sync and rename), so it pays the round trip three times, which an fsync
hides on Linux (5 ms) and does not quite on macOS (APFS `fsync` without
`F_FULLFSYNC` is ~0.1 ms). The round trip (owner → pool thread → owner wake → Actor
run again) costs about 4–5 µs per call on Linux and 22–24 µs on macOS over the system
call itself (the macOS thread wake-ups are slower);
small calls (Stat, Size, a 64-byte Read or Write) pay it in full, a
`fsync`-bound WriteFile and a 64 KiB write mostly hide it. One domain's
parallel throughput is bounded by the wake-ups (each completion wakes the
owner once; each submit wakes a pool thread), not by the number of pool
threads: more threads made it slower (Linux 9 threads: 107–183 k/s
against 4 threads' 320–330 k/s; macOS 30 k/s against 42 k/s), because the
pool broadcasts its work condition after every task and wakes every idle
thread. Signalling one thread per queued task would remove that herd; it
is a blocking-pool change left for later (resolve shares it). The
other Actors of the domain are unaffected by the wait (the nonblocking
test: Call max latency 56–384 µs during a 2 s stuck write, baseline
52–142 µs, macOS). Batching completions or inlining small calls (Stat,
Size; §10.3) are the levers if this matters; neither is done.

## Verification

macOS: `make -k test` (all pass but `lint`, whose only complaint is the
existing `tests/net/sim/sim_test.go` formatting under this Go 1.27.1
gofmt, a file this work does not touch), `make test-vfs-async-san
test-server-fs-san`, `make CC=clang test-vfs-async-tsan
test-server-fs-tsan`, `make test-peer-server-tls`; `make vmsize vfssize`
before and after (34423 / 4959 bytes, unchanged).

Linux (workstation, `/tmp/gogo-asyncfs`, `taskset -c 0-15`): `test-vfs
test-fs-host test-server-blocking test-vfs-async test-server-fs
test-server-workers test-peer-worker test-peer-server test-server`, the
`-san` targets (LeakSanitizer active) and `CC=clang` `-tsan` targets of
`test-vfs-async test-server-fs test-server-blocking`.

Soak pilot (Linux, 45 min, `SOAK_CPUS=0-15 tools/peersoak/run.sh -duration
45m -fs`, defaults otherwise: 4 permanent + 1 transient gogopeer-tls
processes, 3 domains each): PASS, 0 violations; faults hup 8, join 20,
kill 13, term 13; 40 quiet checks ok; the filer did 465806 write–Sync–
read-back operations without a mismatch (max 68 ms) and 129 new boots
found their predecessor's last synced file whole; RSS 18–19 MiB per
process.
