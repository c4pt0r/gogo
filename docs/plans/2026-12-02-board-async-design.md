# Design: blocking operations off the VM task on the ESP32-S3 boards

Status: draft for review, 2026-12-02. No code yet. Base: origin/main
b2ca3baa. Section 13 lists the questions only the owner can answer, each
with a recommended answer.

Related: the server's non-blocking `gogo/fs`
([design](2026-12-01-host-async-fs-design.md),
[record](2026-12-01-host-async-fs.md)); `docs/known-issues.md` ("Storage
calls are synchronous", "Some operations cannot be preempted", "The TLS
handshake stalls the board", BLE "Open and close block", BLE "Memory",
embedding "A blocking hook or driver holds up the VM").

## 1. Problem

On a board the VM is one FreeRTOS task (`gogo_vm`, core 1, priority 5,
16 KB stack; `platform/esp32s3/main/main.c`). Every driver call runs on
it, so a call that blocks stops every actor, timer and port event:

| Operation | Where | Stall today |
|---|---|---|
| `/sd` calls (FatFs over sdspi, Cardputer ADV only) | `fs_fat.c`, `runtime/vfs/fat` | ms per call, sometimes hundreds of ms; the first exFAT `Usage` can take seconds |
| `/flash` calls (LittleFS on the `gogofs` partition) | `fs_lfs.c`, `runtime/vfs/lfs` | tens of ms per 4 KB erase |
| TLS 1.2 ECDHE step (ClientKeyExchange: key generation and agreement) | `runtime/net/tls/tls.c` | 204 ms X25519, ~300 ms P-256 (StickS3, measured) |
| `ble.Open` (controller and NimBLE host start, host sync) | `ble_esp.c`, `ble_host.c` | not measured; up to `BLE_HOST_SYNC_MS` (2 s) when the host does not sync |
| BLE port close (host stop, phone acknowledges the disconnect) | same | up to 2 s with a phone connected |

The `/flash` case differs from the others: ESP-IDF disables the flash
cache on both cores while it erases or writes the internal SPI flash, and
the VM's code runs from flash, so the VM stalls whichever task issues the
erase. Moving `/flash` calls to another task gains nothing unless the
flash can suspend its erase (section 9).

## 2. Goals and non-goals

Goals
- G1 Programs do not change. Every API, error code, message and
  documented rule stays; existing programs, the book's examples and
  `gogo/journal` work unchanged. Where other actors can now run during a
  call, the rules are the server's (section 7), listed exactly.
- G2 Only the calling actor waits during a slow storage call or TLS
  handshake step; the other actors, timers and ports keep running.
- G3 Internal RAM: every new task stack and buffer is budgeted (section
  10), measured with `heap_caps` free / minimum free, and paid only by
  firmware that has the feature.
- G4 VM core size change ≈ 0 (section 11).
- G5 Most of the work is testable without a board: the host simulator
  (`gogo-sim`, `platform/unix`) runs the same asynchronous code paths.

Non-goals
- New APIs (futures, callbacks, "async" variants). Actors are the unit of
  concurrency.
- TLS 1.3; offloading the sliced ECDSA checks or an RSA chain (section
  8.7 leaves a door open); interruptible ECDHE in mbedTLS (an
  alternative, section 12).
- A parkable `port.Open` in the VM core.
- Embedding hosts (`libgogo`, the Go binding): documentation only
  (section 8.8).
- `/flash` asynchronous without flash suspend (it cannot help, section 9).

## 3. Facts the design rests on

- The server already parks a `gogo/fs` caller (`GOGO_FS_ASYNC`):
  `B_FS` decodes and decides on the VM thread (path rules, Busy, TooMany,
  Closed, owner-only), submits a `VfsReq` to a `VfsExecutor`, returns
  `VM_BUILTIN_PARK`; the interpreter leaves `pc` on the BUILTIN and returns
  `RUN_WAIT` (`runtime/vm/interp.c`, the retry-on-wake of `B_RECEIVE`);
  when the completion arrives (the vfs `PortSource`), the actor is woken,
  runs the same instruction again and builds its result on its own heap.
  A 16-bit tag in `Actor.pad16` (padding) guards against PID reuse.
  Large calls go in pieces (`VFS_CHUNK`, 64 KiB on the server). A
  WriteFile claims its target (a PSEUDO slot); a request still running
  keeps its slot (CLOSING) and its path Busy until it returns; the file
  handle (`VfsFile`) is reference counted so the last holder closes it.
- `runtime/vfs/exec.c` (`vfs_exec`) runs a request on any thread against
  host buffers only. Executor callbacks run on the owner thread except
  `now_us`, `file_alloc`, `file_free`.
- Under the firmware flags, the VM core with `-DGOGO_FS_ASYNC=1` is 4
  bytes larger (34423 → 34427, `tools/vmsize.sh` with `FW_DEFS`
  extended). The vfs library grows from 4959 to 15847 bytes in the server
  build (that figure includes server-only parts).
- `platform_notify()` wakes the VM task from any task or ISR (a task
  notification; `platform_wait` takes it).
- The TLS port runs one `mbedtls_ssl_handshake_step` per drain. Its bio
  callbacks touch only `TlsConn` fields (`tx_base`, `tx_len`, `tx_acked`,
  `rx`); `bio_send` always answers the first offer of a record with
  `WANT_WRITE` (TCP then sends from mbedTLS's buffer), and the next step
  flushes again. In mbedTLS 4.1.1 (the IDF v6.1.1 component and the
  host's source), `mbedtls_ssl_handshake_step` starts with
  `mbedtls_ssl_flush_output` (`ssl_prepare_handshake_step`), which returns
  0 at once when `out_left == 0`. `ssl_write_client_key_exchange`
  (`ssl_tls12_client.c`) does `psa_generate_key`,
  `psa_export_public_key`, `psa_raw_key_agreement`, `psa_destroy_key`,
  advances the state, then writes the handshake message
  (`mbedtls_ssl_write_handshake_msg_ext(ssl, 1, 1)`: checksum update, a
  plaintext record, a forced flush). It reads no input and no clock.
  Key derivation (the PRF) is in the next state's step.
- mbedTLS on both sides is built with `MBEDTLS_THREADING_C` (host:
  `runtime/net/tls/config/gogo_crypto_config.h`; IDF: the default, which
  `sdkconfig.defaults` does not change; Wi-Fi's WPA crypto already uses
  PSA from another task). The mbedTLS allocator on the board
  (`tls_mem_calloc`) takes a spinlock and is task-safe.
- NimBLE runs its own host task (core 0); `ble_host_acquire` creates it
  and waits for the sync; `ble_host_release` waits for the stop.
- FatFs is built reentrant by IDF, but `fs_fat.c` wraps its mutexes into
  no-ops because only the VM task calls in. LittleFS has a lock
  (`LfsOpts.lock`) because the console task (`gogo push`) calls in too.
- `/sd` is on SPI2 (DMA), the LCD on SPI3. StickS3 has no `/sd`.
- Internal RAM is tightest on the Cardputer ADV (no PSRAM): Wi-Fi, a
  TLS connection at its peak and an open `ble` port leave about 40 KB
  free at the worst moment (measured on a StickS3 built without PSRAM).
- CPU0's idle task is watched by the task watchdog (5 s, panic) and feeds
  the RTC hang guard; CPU1 is not watched (the VM may run long).

## 4. Overview

One mechanism, three users:

```
 VM task (core 1)                          I/O helper task (core 0, prio 2)
 ────────────────                          ────────────────────────────────
 B_FS on /sd:   decide, copy piece ─┐
 tls drain:     CKE step ready ─────┼──▶ FIFO of IoJob ──▶ job->run()
 ble open/close: radio start/stop ──┘                       (FatFs, PSA ECDHE,
                                                             NimBLE start/stop)
 PortSource pending(): job DONE? ◀──── state = DONE (release), platform_notify()
 → wake the parked actor / step the handshake / post the port's events
```

- **The I/O helper** (section 5): one FreeRTOS task per firmware, created
  on first use, only in firmware that has `/sd`, `tls` or `ble`. It runs
  jobs in submission order. A job touches only memory the VM thread
  handed over and never the VM.
- **Storage** (section 6): the server's parked `B_FS`, unchanged in
  structure, with a board executor over the helper, board-sized pieces,
  and a per-mount choice: `/sd` asynchronous, `/flash` synchronous (until
  section 9 says otherwise).
- **TLS** (section 8): the ClientKeyExchange step alone runs on the
  helper; the connection's mbedTLS context belongs to the helper for that
  step.
- **BLE** (section 8.6): open and close return at once; the radio's
  start and stop run on the helper; the port's events come when the
  radio is up, as today.
- **`/flash`** (section 9): an experiment with
  `CONFIG_SPI_FLASH_AUTO_SUSPEND` decides whether `/flash` joins `/sd`.

## 5. The I/O helper

### 5.1 Interface (shared C, `runtime/board/iohelper.h`)

```c
enum { IOJ_IDLE, IOJ_QUEUED, IOJ_RUNNING, IOJ_DONE };
typedef struct IoJob {
    struct IoJob *next;            /* the helper's queue */
    void (*run)(struct IoJob *j);  /* helper thread: no VM access */
    uint32_t state;                /* IOJ_*: atomic; DONE is a release store */
    uint32_t cancel;               /* atomic: set by the VM side; run() may skip its work */
    uint32_t us;                   /* run time (stats) */
} IoJob;

typedef struct IoHelper {
    void *ctx;
    /* VM thread. 0: queued (QUEUED); -1: no helper (it could not be
     * created): the caller runs j->run itself, now, on the VM thread. */
    int (*submit)(void *ctx, IoJob *j);
    /* VM thread, at VM stop: waits until no job is QUEUED or RUNNING. */
    void (*drain)(void *ctx);
} IoHelper;
```

- Jobs live in their user's memory (a vfs request block, the `TlsConn`,
  the `BleBoard`); the helper allocates nothing per job. The VM side
  frees a job's memory only after it has seen `IOJ_DONE` (acquire), on
  the VM thread.
- Completion: the helper sets `IOJ_DONE` and calls the host's wake
  (`platform_notify` on the ESP32-S3). Each user's existing `PortSource`
  checks its own jobs' state in `pending()` / `drain()`, so the helper
  adds no event source (the firmware's `GOGO_MAX_SOURCES` grows by one
  only for the vfs source when `/sd` is asynchronous).
- Order: one helper, one FIFO: jobs run in the order the VM thread
  submitted them. For storage this makes execution order equal to the
  VM-thread decision order (stronger than the server's pool).
- No cancel of a running job: a running FatFs call, ECDHE or NimBLE stop
  runs to its end. `cancel` lets a queued job skip its work (a dead
  actor's queued fs request, as on the server).
- `VmBoard` (`runtime/vm/host.h`) gets `const struct IoHelper *io`: a
  table field, no VM code. NULL: today's behaviour everywhere.

### 5.2 ESP32-S3 implementation (`platform/esp32s3/main/iohelper_esp.c`)

- Task `gogo_io`, pinned to core 0, priority 2 (above the LCD render task
  1, equal to the config task, below every ESP-IDF task: Wi-Fi 23,
  esp_timer 22, NimBLE host). Core 1 belongs to the VM.
- Created by the first `submit` (`xTaskCreatePinnedToCore`, internal
  RAM) and never deleted: firmware that never touches `/sd`, TLS or BLE
  pays nothing at run time. If creation fails (no memory), `submit`
  answers -1 for the rest of the boot and the callers run inline: exactly
  today's synchronous behaviour, logged once
  (`gogo: io helper not started (free N): calls block the VM`). Once the
  helper exists the VM thread never runs a job inline, so FatFs keeps a
  single caller at any time (its no-op mutexes stay correct).
- Queue: an intrusive list under a `portMUX` spinlock plus a task
  notification to the helper; no FreeRTOS queue object.
- Stack: 6144 bytes at first, trimmed in phase 2 to the measured
  high-water mark over the worst job (FatFs with LFN and exFAT on the
  stack, PSA X25519 / P-256, `nimble_port_init`) plus 1 KB; target
  5120. `gogo device stats` gains `io_stack_free`, `io_jobs`,
  `io_max_us`, `io_inline` (calls run inline because no helper).
- Watchdog: the helper must never keep CPU0's idle task off for long.
  Jobs that wait on DMA (SD) or semaphores (NimBLE) block; the only long
  CPU-bound jobs are the ECDHE (≤ 0.3 s) and the first exFAT `Usage`
  scan. The SD disk-read hook (`fs_fat.c`) yields with `vTaskDelay(1)`
  when the current job has run 200 ms without blocking. Phase 2 measures
  the exFAT scan with the task watchdog armed.
- Built only when `CONFIG_GOGO_SD || CONFIG_GOGO_TLS || CONFIG_GOGO_BLE`
  and the developer switch `CONFIG_GOGO_IO_HELPER` (default y; off gives
  today's firmware, for A/B measurements; section 13 Q4).

### 5.3 Host implementations (`platform/unix/iohelper_unix.c`)

`gogo-sim` takes `--io-helper step|thread|off` (a test flag; section 13
Q5 for the default):
- `step`: `submit` runs the job at once on the VM thread and marks it
  DONE; the caller still parks and is resumed by its source on the next
  scheduler round. Deterministic (golden outputs stay stable) and it
  exercises every park/resume path. Windows builds have this mode only.
- `thread`: one pthread, the ESP32-S3 semantics (FIFO, wake through
  `gogo_host.wake`). With `--io-delay-ms N` (test flag) every job sleeps N
  ms first: the stand-in for a slow card or a 300 ms ECDHE.
- `off`: no helper (`VmBoard.io` NULL), today's behaviour.
`gogo-sim --board cardputer` mounts `/sd` asynchronous and `/flash`
synchronous, as the firmware will; `--board sticks3` has no `/sd`.

## 6. Storage

### 6.1 Per-mount mode

`VmMount` gets a flags byte; `VM_MOUNT_ASYNC` marks a mount whose calls
go through the executor. `vfs_init` attaches the asynchronous state
(`vfs_async_attach`) when any mount has the flag and the board has an
`io`. `B_FS` dispatches each call by its mount (paths by prefix, file
calls by `slot.mnt`): an asynchronous mount takes the parked path, a
synchronous one the existing synchronous code. The slot table is shared,
so the Busy / TooMany / owner rules see every open file whichever mount;
a slot keeps the `VFS_S_ASYNC` bit to say how its file is held (the
`file` port's close must test that bit, not `vm->vfs->as`, which today
routes every close to `async_close` once attached). Cross-mount renames
are `BadPath` already, so no call spans both modes.

Board mounts: Cardputer `/sd` async; `/flash` sync on both boards until
section 9 decides. The server keeps every mount async.

### 6.2 The board executor (`runtime/vfs/exec_io.c`)

A `VfsExecutor` over an `IoHelper`, used by the firmware and by gogo-sim:
- `submit` (VM thread) allocates one request block from the VM arena
  (`vm_chunk_alloc`): `IoJob`, the `VfsReq` (234 bytes on 32-bit), the
  data piece, the result area. The arena is already reserved internal
  RAM, so storage requests take nothing from the 40 KB of free heap; the
  block does not move and is freed on the VM thread after DONE. At most
  `IO_FS_INFLIGHT` blocks (default 2: one running, one queued) exist;
  beyond that `submit` says `VFS_X_AGAIN` and the call waits in the
  existing owner-side FIFO (a `Wait`, never `Busy`).
- `run` (helper) is `vfs_exec` into the result area; a request whose
  `cancel` is set and whose file handle was dropped returns without
  touching the medium (the server's rule).
- `ready` / `take` / `done` walk the executor's in-flight list for DONE
  blocks (VM thread). `cancel(ticket)` sets `IoJob.cancel`.
- `file_alloc` / `file_free`: `heap_caps_malloc` internal (task-safe);
  a `VfsFile` is about 90 bytes, one per open `/sd` file.
- `charge` / `uncharge` (ReadDir's gathered names): against the VM
  arena's free bytes minus a reserve, so a ReadDir that would starve the
  arena is `NoMemory`.
- No deadline: boards have no `fs-timeout-ms`; `Timeout` never comes from
  `gogo/fs` on a board, and the DEAD state never arises.

### 6.3 Board sizes

| Constant | Server | Board |
|---|---|---|
| `VFS_CHUNK` (Write, WriteAt, WriteFile, ReadFile pieces) | 64 KiB | 2 KiB |
| `RF_FIRST` (ReadFile's first piece) | 16 KiB | 2 KiB |
| `DIR_PIECE` (ReadDir names per request) | 16 KiB | 2 KiB |
| `Read` | one request, ≤ 4096 (`VFS_READ_MAX`) | same |
| slot table | grows from 8, `fs-open` cap | 4 program files (`GOGO_FS_MAX_OPEN`) + 2 PSEUDO / CLOSING spares |

All become `#ifndef` defaults in `vfs.h`, set by the firmware and by
gogo-sim's board profile. A 2 KiB piece is four SD sectors: the per-piece
helper round trip (two task notifications across cores, expected tens of
µs, measured in phase 2) is small next to an SD transfer.

### 6.4 ReadFile without a second copy

The server gathers a ReadFile in a host buffer the size of the file and
builds the `Bytes` at the end, because a heap `Bytes` cannot stay
unrooted between pieces. On a board that doubles a large read's memory.
Instead, when the first piece reports the size:
- the resumed `B_FS` (the caller is running) allocates the result with
  `bytes_make` (may collect, charges the caller, as the synchronous code
  does) and pins it with `bytes_retain`, keeping the term in the `Wait`;
- each later piece completes into the request block and is copied into
  the pinned block **on the VM thread**, after the caller is found alive
  (`live()` and the tag), so a caller that died (its pins dropped by
  `bytes_actor_exit`) is never written to;
- the last resume stores the term in the result register, then
  `bytes_release`s the pin.
Files ≤ `GOGO_BYTES_INLINE` (64 bytes) fit the first piece and are built
on the heap at resume, as now. This replaces the host gather on the
server too (one implementation; the server's tests cover it).

### 6.5 Positioned reads

`lfs_be` and `fat_be` gain `read_at` (seek + read) so `Read` and
`ReadFile` keep their offset on the VM thread, as on the server: a result
that no longer fits the caller (NoMemory at resume) leaves the file
position where the synchronous code would.

## 7. Semantics on a board: which server rules apply

While a storage call is in flight, other actors now run. The rules below
are the server's (book 9.8, known issues "Server: …"), kept exactly; the
column says whether a board program can observe them.

| Rule | Applies on boards | Observable by a program |
|---|---|---|
| Every decision (path rules, Busy, TooMany, Closed, owner-only, mount checks) is made on the VM thread when the call starts; error codes unchanged | yes | no change |
| The caller waits; its mailbox fills but is not read while it waits | yes | as today (today nobody runs) |
| A File with a request in flight is BUSY | yes | no (only its owner may use it, and the owner waits) |
| WriteFile claims its target for the whole call: another actor's `Open(Write/Append)`, `Remove` or `Rename` of that path meanwhile is `Busy` | yes | yes, newly: today no other actor runs during a WriteFile |
| PSEUDO claims do not count against the 4 open files | board rule (section 6.3) | no: `WriteFile` with 3 files open works, with 4 open it is `TooMany`, both as today |
| A slot whose request still runs after its File was closed (its owner was killed) stays CLOSING: counts against the table, keeps its path Busy | yes | yes, for at most that request's duration: a 4th open can be `TooMany` and a write open of that path `Busy` meanwhile |
| Pieces: other actors' calls may run between the pieces of one Write / WriteFile / ReadFile / ReadDir | yes | yes: a `ReadDir`, `Stat` or other File may see a Write half done, as data written before `Sync`/`Close` was never guaranteed |
| An unfinished write is uncertain: a Write whose actor is killed may have written some pieces | yes | yes, newly: today a kill took effect only after the call returned |
| A WriteFile abandoned between pieces removes its temporary; the target is untouched | yes | yes (better than a half-written target) |
| A dead actor's queued request does not touch the medium; a path call (Stat, Rename) already sent runs once | yes | only through the medium |
| Order of calls = order the VM thread started them (one FIFO helper) | board: exact | no |
| `fs-timeout-ms` → `Timeout`, DEAD files | no | — |
| Per-domain pool share, `fs-open`, budget nodes, read-only mounts, domain restart, `--fs` | no (server only) | — |
| `/flash` calls (sync mount) | stop every actor, as today | unchanged until section 9 |

The two "newly" rows go into known issues and book chapter 9 (storage)
with the board's wording; they are the server's rules, so programs that
follow the book already handle them.

## 8. TLS: the ClientKeyExchange step on the helper

### 8.1 Which step

Only the step that starts in state `MBEDTLS_SSL_CLIENT_KEY_EXCHANGE` (the
ECDHE generation and agreement, the measured 204 / 300 ms). It reads no
input and no clock (section 3). Every other step stays on the VM thread
as today.

### 8.2 Hand-off

In `handshake()` (VM thread), when the state is CLIENT_KEY_EXCHANGE and
the board has an `io`:
1. `mbedtls_ssl_flush_output(&t->ssl)` on the VM thread. Not 0: return
   (TCP still owes an ACK for earlier output; the ACK kicks the drain, as
   today). 0: nothing is outstanding, so `t->tx_len == 0` and TCP holds
   no pointer into mbedTLS's output buffer.
2. Swap the bio to the offload bio: `mbedtls_ssl_set_bio(&t->ssl, &t->off,
   off_send, off_recv, NULL)`. `off_send` returns `WANT_WRITE`,
   `off_recv` returns `WANT_READ`; neither touches the `TlsConn`.
3. Set `TS_OFFLOAD`, submit `t->job` (`run`:
   `r = mbedtls_ssl_handshake_step(&t->ssl)`, time it).
4. The step runs on the helper: its flush is a no-op (`out_left == 0`);
   it computes, writes the ClientKeyExchange record into `out_buf`, and
   its forced flush gets `WANT_WRITE` from `off_send`, leaving the record
   pending (`out_left > 0`), exactly as the real `bio_send`'s first offer
   does today.
5. Completion (the tls layer's `pending()` sees DONE; `drain` on the VM
   thread): restore the real bio, clear `TS_OFFLOAD`, record
   `offload_us`, then handle `r` as `handshake()` does, except that
   `WANT_WRITE` sets `TS_KICK`: nothing was given to TCP, so no ACK will
   come, and the next drain's step must run to flush the record through
   the real `bio_send` (first offer, TCP sends). Missing this kick stalls
   every handshake (review focus 2).

### 8.3 Ownership while offloaded

From submit until the VM thread takes the completion, the helper owns
`t->ssl` (the context, its handshake parameters, its record buffers and
the PSA key it creates). The VM thread may:
- receive into `t->rx` (`u_rx`), count ACKs (`u_acked`), answer `u_tx`
  (length 0), run TCP timers, set `TS_KICK`, `TS_FIN`, `TS_SHUT`;
- queue `Out`s (`t_command`; they wait for `TS_HS_DONE` anyway).
It must not call any `mbedtls_ssl_*` on the context: `drive()` skips the
connection while `TS_OFFLOAD` is set (pump and `close_notify` only run
after the handshake; `handshake()` is the only caller before it). The
time hooks are not needed on the helper (no clock read in this step);
the helper thread's `clock_vm` stays NULL, and a test asserts that no
time hook runs during an offloaded step.

### 8.4 Cancellation: the connection or its owner dies

`conn_free` (port close, owner exit, TCP reset or timeout, `NoRoute`,
handshake `TimeoutMs`) on an offloaded connection does not free it. It
marks it a zombie: the TCP side ends as today (`t->c` and the
`TcpUpper` link cleared, `Closed` posted by TCP's rules), and the
`TlsConn` waits for its job. The completion path sees the zombie flag
and frees it (`mbedtls_ssl_free`, `mbedtls_ssl_config_free`,
`verify_free`, `hw->free`) on the VM thread. The ECDHE cannot be
interrupted, so a zombie lives at most one step (~0.3 s). At VM stop,
`io->drain` waits for it first.

Whether the zombie still counts as the stack's one TLS connection
(`GOGO_TLS_MAX` 1: a new `tls` open in that window is refused, as a
second open is today) or a second context may be allocated beside it is
section 13 Q2.

### 8.5 Stats and checks

`TlsStats` gains `offloads`, `offload_max_us`; `max_step_us` keeps
measuring the VM-side slices only, so on a board it drops from 204 ms to
the largest sliced step (11 to 50 ms measured). A firmware with offload
fails to build without `CONFIG_MBEDTLS_THREADING_C` (`#error` in the
ESP glue).

### 8.6 BLE: open and close driven by events

The radio side becomes a small state machine in `runtime/ble/ble.c`
(shared with gogo-sim): IDLE → STARTING → UP → STOPPING → IDLE, with the
slow parts as helper jobs. `BleHal.start` splits into:
- `start_check` (VM thread, fast): provisioning active → `Busy`;
  internal RAM below the start floor → `NoMemory` (skipped when a STOP
  job is pending: the stopping stack gives its ~65 KB back before the
  new start runs, and the start job checks the floor itself);
  `ble_config_decode` as today; values dropped here, not in the job (so
  a `SetValue` right after `Open` is kept).
- `start` (helper job): `ble_host_acquire` (controller, host task, wait
  for sync), build the GATT tables, advertise.
- `stop` (helper job): stop advertising, `ble_host_release` (up to 2 s
  with a phone connected), drop the values.

Program view: `ble.Open` returns as soon as `start_check` passes; the
port is open and advertising begins when the job finishes (a phone
cannot connect earlier, so to the program this is "no phone yet").
`SetValue` before then is stored. `SendNotify` before a connection is
`NotifyFailed{Closed}` as today. Closing the port returns at once:
events stop at once (`accepting = false`), the stop runs on the helper.
An `Open` while a stop is pending is accepted and its start job queues
behind the stop (FIFO). A start that fails in the job (the stack did not
start, rare once the checks passed) cannot be an `Open` error any more;
section 13 Q1 decides how the program learns of it. Memory a closed port
held comes back when the stop job ends, not when the close returns
(documented). Provisioning at boot (`ble_prov_boot`) runs before the VM
and is unchanged.

### 8.7 Later, not in this plan

The sliced ECDSA steps (ServerKeyExchange, the chain: ~1.75 s of CPU on
core 1 in 11–50 ms slices) resume without reading input once
`CRYPTO_IN_PROGRESS` was returned, so the same hand-off could move them to
core 0 too. Not proposed now: they already let actors run.

### 8.8 Embedding hosts

No change. The known issue "A blocking hook or driver holds up the VM"
stays, with its workaround (do slow work on a goroutine or thread, report
back with `Poster.Post` / `PortPost`). The helper is a board facility,
not a `libgogo` API; whether `libgogo` should accept a `VmBoard.io` is a
separate question for later.

## 9. `/flash`: the auto-suspend experiment

### 9.1 What the option is (ESP-IDF v6.1.1, the release image)

`CONFIG_SPI_FLASH_AUTO_SUSPEND`, menu "Main Flash configuration →
Optional and Experimental Features (READ DOCS FIRST)", default n,
depends on `SOC_SPI_MEM_SUPPORT_AUTO_SUSPEND` (1 on the S3) and
`!SPI_FLASH_ROM_IMPL`. With it, `spi1_start` no longer disables the
caches during an SPI1 erase/program; the MSPI hardware suspends the
erase/program when a cache miss needs the flash and resumes it after.
Code in flash (the VM) keeps running, at the cost of a longer erase.
Constraints from the IDF docs and source:
- The flash chip must support suspend (75h / 7Ah, SUS bit in SR2 bit 7 or
  SR bit 15). The driver's capability table enables it only for: GD
  0xC84016/17/18 and 0xC84319, Winbond 0xEF4017, XMC-D (manufacturer
  0x46, or 0x20 with the SFDP bit), FM (0xA1). For any other ID,
  `esp_flash_suspend_cmd_init` fails and the firmware does not boot
  (`esp_flash_init_default_chip` returns the error). Recovery is a
  normal `gogo flash` (ROM download mode does not depend on the app).
- Frequent interrupts or cache misses lengthen the erase ("ISR interval
  minus ISR time" must exceed tSUS, ~40 µs typical; otherwise the CPU
  starves and the task watchdog may fire). IDF suggests running only
  real-time code above the eraser's priority. Our VM misses the cache
  constantly, Wi-Fi and BLE interrupt often, and the LCD render task
  draws: the erase may slow a lot.
- Related options: `SPI_FLASH_SUSPEND_TSUS_VAL_US` (50), `TRS` (50),
  `SPI_FLASH_AUTO_CHECK_SUSPEND_STATUS` (n; WIP-bit polling, faster),
  `SPI_FLASH_PLACE_FUNCTIONS_IN_IRAM` (may be turned off only with
  auto-suspend: ~10 KB more internal RAM). `SPI_FLASH_SOFTWARE_RESUME`
  and `SPI_FLASH_DISABLE_SCHEDULER_IN_SUSPEND` need `FREERTOS_UNICORE`:
  not for us.
- The octal PSRAM of the StickS3 shares the MSPI with the flash; with
  caches kept on, PSRAM stays reachable during an erase (today it does
  not).

### 9.2 Procedure (needs each board; nothing ships before it)

1. **Chip ID** (no firmware change): `esptool flash_id` on each board;
   record manufacturer and device ID. Not in the list above: outcome A
   for that board, stop.
2. **Firmware pair**, same commit: baseline, and baseline plus a
   fragment `sdkconfig.flash-suspend` (`CONFIG_SPI_FLASH_AUTO_SUSPEND=y`).
   Both with `/flash` as an **asynchronous** mount (an experiment
   switch): with auto-suspend but a synchronous mount the VM is the
   eraser and waits anyway. Boot log must show "Flash suspend feature is
   enabled".
3. **Probes**:
   - VM level: `platform/esp32s3/examples/stallprobe` (new): an actor
     sleeping 1 ms in a loop records the largest gap between wakes
     (`actor.Now`), a histogram, and prints them every 10 s.
   - Task level (experiment firmware only, `CONFIG_GOGO_STALL_PROBE`): a
     task on core 1 at priority 6, its code in flash, waking every 1 ms
     (`vTaskDelay(1)`) and recording the lateness with
     `esp_timer_get_time`; and the same loop with the probe in IRAM, to
     tell "cache stalled" from "scheduled late".
4. **Workload**: an actor writing 64 KB files to `/flash` (WriteFile,
   then a Write loop of 4 KB, `Sync`, `Remove`), so LittleFS erases
   continuously; per-call latency and bytes/s recorded. Runs: Wi-Fi off;
   Wi-Fi connected with an HTTP poll; BLE port open with a phone
   connected; screen console on. 5 minutes each, both firmwares.
5. **Soak**: 1 hour of the workload plus a reader verifying CRCs of
   files written earlier, with Wi-Fi and BLE on; then a power cut during
   writes, reboot, LittleFS mount and CRC check, 10 times.
6. **Record** per board and firmware: VM gap p50 / p99 / max, task-probe
   lateness, erase+write throughput, any watchdog reset, any corruption.

### 9.3 Outcomes and what follows

| Outcome | Condition (per board) | Action |
|---|---|---|
| A. Unsupported | chip not in IDF's list, or the suspend firmware does not boot | `/flash` stays synchronous on that board; known issues gain the measured erase stall; book: put `/flash` writes in actors whose latency does not matter, prefer `/sd` on the Cardputer |
| B. Works | VM gap p99 ≤ 5 ms and max ≤ 20 ms during erases, throughput ≥ 50 % of baseline, no reset or corruption in the soak (thresholds: section 13 Q3) | that board's sdkconfig sets auto-suspend; its `/flash` mount becomes asynchronous (same executor; LittleFS's lock already allows two callers); consider `SPI_FLASH_PLACE_FUNCTIONS_IN_IRAM=n` (+~10 KB internal RAM) as a separate measured step |
| C. Works, too slow | stalls gone but throughput < 50 % | owner decides (Q3): either B with the slowdown documented, or A |
| D. Unstable | any watchdog reset, corruption or boot failure in the soak | A, and the result recorded; not retried without an IDF change |

Without auto-suspend nothing is gained by an asynchronous `/flash`: the
erase disables the caches of both cores whichever task issues it, and
LittleFS's reads go through SPI1 with the cache disabled too.

## 10. Memory budget

Internal heap, Cardputer ADV (the tight one); StickS3 the same minus
`/sd`:

| Item | Where | Bytes | When |
|---|---|---|---|
| helper stack | internal heap | 6144 first, target 5120 (HWM + 1 KB) | from first use, never freed |
| helper TCB and queue state | internal heap + .bss | ~400 | from first use |
| `VfsFile` | internal heap | ~90 each | per open `/sd` file |
| fs request blocks | VM arena | ≤ 2 × (234 + 2048 + 16), 4.4 KB for a `Read` of 4096 | per call in flight |
| `Wait` | VM arena | ~360 | per waiting caller |
| `VfsAsync`, slot table, PID table, stats | VM arena | ~500 | once, at attach |
| `VfsState` growth | .bss (vfs fixed state, gate 3072) | ~40 | firmware with `/sd` |
| TLS job | inside `TlsConn` (PSRAM on StickS3) | ~20 | per connection |
| BLE job | `BleBoard` (.bss) | ~20 | `ble` firmware |
| zombie TLS context | mbedTLS allocator | ≤ 34 KB peak, ≤ 0.3 s | only if Q2 allows a second context |

New permanent internal heap: about 5.5 KB once the helper has started;
storage requests come from the already reserved VM arena (they compete
with actors, as the synchronous `Read` result did). Possible offset: the
VM task's 16 KB stack no longer needs room for FatFs and the ECDHE; if
phase 2 measures a lower high-water mark, the VM stack can shrink by the
difference (section 13 Q6).

How it is measured (phases 2–4, on each board, A/B firmware from one
commit with `CONFIG_GOGO_IO_HELPER` on and off):
- `gogo device stats`: `heap_free`, `heap_min`
  (`heap_caps_get_free_size` / `get_minimum_free_size`,
  `MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT`), `io_stack_free`, the VM's
  `console_stack_free`-style high-water mark for `gogo_vm`, `tls_mem`
  now/peak, arena used;
- scenario: boot, Wi-Fi up, `ble` port open with a phone connected, an
  https GET loop and a `/sd` write–Sync–read-back loop for 10 minutes,
  one stats line a minute;
- acceptance: `heap_min` with the helper ≥ `heap_min` without − 6 KB, no
  allocation failure logged, stack high-water ≥ 1 KB free on every task.

## 11. VM core and library size

| Build | VM core (`tools/vmsize.sh`) | Other |
|---|---|---|
| StickS3 (no `/sd`), `/flash` sync | unchanged (34423 at b2ca3baa) | tls +~0.5 KB (offload), ble +~0.5 KB (state machine), platform +~1.5 KB (helper) |
| Cardputer (`/sd` async: `GOGO_FS_ASYNC=1`) | +4 bytes (the park line in `interp.c`; measured 34423 → 34427 under firmware flags) | vfs +~9–11 KB code (the async half without the server's parts; `make vfssize` gives the number), fixed state +~40 B |
| either board after outcome B | +4 bytes | as above |

`VmBoard.io`, `VmMount.flags`: data only. `Actor.pad16` is padding
already. `actor_lookup_live` and `runq_push` were already roots. TLS and
BLE completions use their existing sources; no VM code changes for them.
Target ≈ 0 holds: 0 or 4 bytes. `tools/vmsize.sh --record` after phase 2.

## 12. Alternatives considered

- **Interruptible ECDHE in mbedTLS** (`psa_*_iop`, P-256 preferred; the
  known issue's suggested fix): keeps one thread, but X25519's
  multiplication is not restartable, so P-256's ~300 ms of CPU would
  still be spent on core 1 (in slices), and IDF's mbedTLS, shared with
  Wi-Fi, would need a maintained patch on every IDF upgrade. The
  offload uses the otherwise idle core 0 and no patch.
- **The whole TLS connection on the helper**: the helper would own the
  context for its life and exchange records with the VM through queues:
  more memory, two-way synchronisation on every record. Rejected.
- **A task per feature** (fs, tls, ble): three stacks of internal RAM
  for work that is rarely concurrent. Rejected for one shared FIFO.
- **Results as messages** (the earlier "Planned" note in known issues):
  a second `gogo/fs` implementation and new messages. Rejected as on the
  server.
- **A parkable `port.Open` for BLE**: would keep `Open`'s late errors,
  but needs a VM core change for one rare failure. Rejected in favour of
  events (the owner's choice).
- **`/flash` async without suspend**: no gain (section 9.3).

## 13. Questions for the owner (with recommended answers)

1. **A BLE start that fails after `Open` returned.** Options: (a) the
   driver posts `port.Closed{Reason: IO or NoMemory}` and the port stays
   inert until the owner closes it (the message and meaning tcp, tls and
   host ports already use; the known issue about the microphone already
   says a port may start sending it without breaking programs);
   (b) silent: logged and counted in `gogo device stats`, the port never
   advertises. *Recommended: (a)*, documented in gogo/ble's comment and
   the book; `ble.Open`'s own errors stay for what is checked at once
   (Busy, NoMemory, BadArg).
2. **A TLS connection closed during its offloaded step.** Its context
   (≤ 34 KB peak) is freed when the step ends (≤ 0.3 s). (a) It still
   counts as the stack's one connection: a `tls` open in that window is
   refused, as a second open is today; (b) a new connection may be
   allocated beside it (two contexts for up to 0.3 s; on the Cardputer
   that can exhaust internal RAM, and Wi-Fi's buffers come from it too).
   *Recommended: (a)*: bounded memory on the Cardputer; the window is
   short and the failure is the existing one.
3. **Thresholds for adopting flash auto-suspend** (section 9.3).
   *Recommended:* VM gap p99 ≤ 5 ms and max ≤ 20 ms while erasing;
   `/flash` throughput ≥ 50 % of today's; zero resets or corruptions in
   the 1 h soak and 10 power cuts; decided per board; outcome C goes to
   A.
4. **Is the I/O helper a `gogo firmware` feature** (`-without iohelper`)
   or only a developer Kconfig switch? *Recommended: Kconfig only*
   (`CONFIG_GOGO_IO_HELPER`, default y, used for A/B measurements and as
   an escape hatch); it changes no API, and the feature list stays about
   hardware and ports.
5. **gogo-sim's default `--io-helper`.** *Recommended: `step`*
   (deterministic, exercises the same park/resume code, golden outputs
   stable); CI also runs the fs, TLS and BLE suites with `thread` and
   under ThreadSanitizer.
6. **Helper creation and the VM stack.** (a) Lazy at first use, inline
   fallback if it cannot start (no cost for firmware that never uses
   it); (b) static at boot, and shrink the VM task's stack by what phase
   2 measures it no longer needs. *Recommended: (a) now; revisit (b)
   with phase 2's numbers* (b only pays if the VM stack shrinks by ≥ 4 KB).

## 14. Phases and acceptance

Boards are unavailable now: every phase lands its host part first;
board items are marked **[board]** and gate only the release notes, not
the merge, except where said. Each phase lands with its docs (known
issues, book, platform README, `docs/design.md`).

**Phase 0: baselines (host now, board later)**
- Host: a test in `runtime/net/tls/test` drives a handshake against the
  net simulator with the hand-off of section 8.2 done inline (offload bio
  swapped, the step run directly, the bio restored, `TS_KICK`): the
  handshake completes and the byte stream equals the non-offloaded run.
  This confirms the mbedTLS 4.1.1 property before any helper exists.
- **[board]** B0 numbers on both boards: ECDHE ms (`tls_stats`),
  handshake total, `heap_min` with Wi-Fi + TLS (+ BLE open), BLE open and
  close ms (with and without a phone), `/sd` call latencies (2 KB and
  64 KB writes, WriteFile, Usage on exFAT), stallprobe gaps during each,
  flash JEDEC IDs, `gogo_vm` stack high-water.

**Phase 1: the helper and the board executor (host)**
- Code: `iohelper.h`, `iohelper_unix.c` (step, thread, delay),
  `exec_io.c`, board sizes, per-mount mode, `read_at` for lfs and fat,
  ReadFile into a pinned handle (server too), PSEUDO outside the cap,
  `file` close by slot bit.
- Tests:
  - `make test-iohelper` and `-tsan`: FIFO order, wake per completion,
    cancel of a queued job, `drain`, inline fallback (`submit` -1).
  - `make test-vfs-async` (+`-san`, `-tsan`) with a board profile
    (`VFS_CHUNK=2048`, 4 files) over `exec_io` in step and thread modes:
    the whole existing suite, plus: 3 files open + WriteFile succeeds and
    4 open + WriteFile is `TooMany` (as sync); WriteFile target claim
    (`Busy` for another writer); ReadFile with a GC of the parked caller
    between pieces (content intact); caller killed between ReadFile
    pieces (ASan: no write after free; the handle gone); mixed mounts
    (`/flash` sync memfs, `/sd` async memfs): Busy across them, close of
    a sync slot while attached, rename across mounts `BadPath`; queue
    full → FIFO, never `Busy`.
  - Server regression: `make test-vfs-async test-server-fs` (+`-san`,
    `-tsan`) unchanged.
  - `make test-sim-async` (new): every golden program and book example
    that uses `gogo/fs`, `gogo/kv`, `ringlog`, `gogo/journal` on
    `gogo-sim --board cardputer` with `/sd`, `--io-helper step` and
    `thread`: output identical to `--io-helper off`.
  - Non-blocking on the simulator: `--io-delay-ms 2000`, one actor writing
    `/sd`, a 10 ms ticker fires ≥ 150 times meanwhile.
  - `make vmsize` unchanged; `tools/vmsize.sh` with firmware flags plus
    `GOGO_FS_ASYNC=1`: +4 bytes; `make vfssize` with board flags: fixed
    state ≤ 3072.

**Phase 2: `/sd` asynchronous in the Cardputer firmware**
- Code: `iohelper_esp.c`, the mount flag in `platform_esp.c`,
  `GOGO_FS_ASYNC` and one more source in `CMakeLists.txt` when
  `CONFIG_GOGO_SD`, the disk-read yield, stats lines.
- Host/CI: IDF v6.1.1 Docker build of both boards and the A/B pair;
  `platform/esp32s3/vmsize.sh`.
- **[board]** Cardputer: the full `examples/sddemo` checklist (never run
  yet) with the helper; stallprobe max gap ≤ 10 ms during 64 KB writes
  and WriteFile (B0: the write's duration); card pulled during a write
  (IO, remount on the next call); first exFAT `Usage` on a large card
  without a watchdog reset; 1 h write–Sync–read-back soak with the
  ticker; helper and VM stack high-water; section 10's heap scenario and
  acceptance; helper round trip per piece (µs).

**Phase 3: TLS offload**
- Code: `tls.c` hand-off, zombie, stats; `VmBoard.io` given to tls on
  both boards and gogo-sim; the threading `#error`.
- Tests (`make test-tls-c`, `test-tls-threads`, `test-tls-asan`,
  `test-tls-tsan`, the Go tests in `tests/net`), in step and thread
  modes: handshake completes; with `--io-delay-ms 300` a 10 ms ticker
  keeps firing (≥ 25 ticks) and `max_step_us` excludes the offloaded
  step; owner killed, port closed, link lost and handshake timeout during
  the offload: no use after free, and the counting `TlsHw` allocator back
  to its baseline after the completion (LeakSanitizer is off for these
  suites; known issues); a `tls` open during a zombie follows Q2; no
  time hook during the offloaded step; the real bio restored; the
  handshake never waits for an ACK after an offload (regression for
  8.2 step 5).
- **[board]** StickS3 and Cardputer: https GET of a few sites (X25519 and
  a P-256-only server); stallprobe max gap during the handshake ≤ 60 ms
  (B0: ≥ 204 ms); `offload_max_us` ≈ B0's ECDHE; handshake total within
  +10 % of B0; 200 handshakes in a loop: `tls_mem` back to 0 and
  `heap_min` stable; Cardputer heap acceptance with BLE open.

**Phase 4: BLE events**
- Code: `ble.c` state machine, `BleHal` split, `ble_esp.c` and
  `ble_unix.c` jobs, Q1's failure report, docs (gogo/ble comment, book
  BLE chapter, known issues "Open and close block" rewritten).
- Tests (`make test-ble`, `test-ble-tsan`, `tests/ble`), with start and
  stop delays injected: `Open` returns at once; `SetValue` before the
  start completes is served to the phone; `SendNotify` before a phone is
  `NotifyFailed{Closed}`; close during STARTING; open during STOPPING
  queues; a failing start job gives Q1's report; provisioning active →
  `Busy` at `Open`.
- **[board]** open and close with a phone connected: stallprobe max gap
  ≤ 10 ms (B0: the open/close time); 100 open/close cycles with no heap
  loss; the memory floor still refuses an open under pressure; `bleprov`
  unaffected.

**Phase 5: `/flash` experiment** (section 9) **[board]**, then the
outcome's action and docs. Ships nothing until the soak passes.

**Phase 6 (optional, measured first)**: VM stack trim (Q6 b); inline
`Size` on `/sd` if the per-call cost shows; offloading the sliced ECDSA
steps (8.7).

## 15. Review focus

1. **mbedTLS ownership during the offload** (8.2–8.4): nothing on the VM
   thread calls `mbedtls_ssl_*` on an offloaded context; the bio swap and
   restore happen only on the VM thread; TCP holds no pointer into
   `out_buf` when the step starts (`flush_output` returned 0).
2. **The kick after an offloaded `WANT_WRITE`** (8.2 step 5): without it
   every handshake waits forever for an ACK that cannot come.
3. **Zombie lifetime**: freed exactly once, on the VM thread, after DONE;
   `io->drain` at VM stop; Q2's accounting.
4. **Cross-task memory**: `IoJob.state` release/acquire; jobs embedded in
   VM-arena blocks freed only after DONE; no VM allocator call on the
   helper (`vm_chunk_alloc` is VM-thread only).
5. **FatFs single caller**: once the helper exists the VM never calls
   FatFs; the inline fallback only when the helper never started; no
   other task touches `/sd`.
6. **Slots with a cap of 4**: PSEUDO claims outside the cap; CLOSING slots
   of killed callers; the `file` port close dispatching on the slot's
   `VFS_S_ASYNC` bit, not on `vm->vfs->as`.
7. **ReadFile into a pinned handle**: `bytes_make` + `bytes_retain` on
   the running caller; pieces copied on the VM thread only after the
   liveness and tag check; `bytes_actor_exit` racing a completion; the
   per-actor handle cap (16) gives the same `NoMemory` as the sync code.
8. **Watchdogs and priorities on core 0**: ECDHE ≤ 0.3 s and the exFAT
   scan versus CPU0's idle task (task watchdog 5 s, RTC hang guard);
   the LCD render task starved during an ECDHE; Wi-Fi unaffected.
9. **BLE ordering**: values dropped in `start_check`, not in the job; the
   floor check while a stop is pending; memory returned after the close.
10. **Determinism**: `step` mode keeps golden outputs; `thread` mode
    differences in interleaving are expected only where actors print
    concurrently; any other difference is a bug.
11. **`/flash` experiment safety**: never ship auto-suspend for a chip
    outside IDF's list; the firmware pair built from one commit; a boot
    failure is recovered with `gogo flash`.
12. **Server regressions** from the shared changes (ReadFile, per-mount
    dispatch, `#ifndef` sizes): the server suites and the golden
    comparison against gogo-server run in phase 1.
