# Blocking operations off the VM task on the boards: implementation record

Design: [2026-12-02-board-async-design.md](2026-12-02-board-async-design.md)
(with the review's fixes and the owner's rulings, its section 13). Boards
were unavailable while this was built: everything below runs on the host
(the simulator, the C suites, sanitizers) and the firmware is built, not
run. What needs a board is listed at the end as TODOs.

## Phase 1: the I/O helper and the board executor (host)

What was built:

- `runtime/vm/iohelper.h`: the helper's interface (`IoJob`, `IoHelper`:
  `start`, `submit`, `drain`; `io_submit` runs a job inline when no helper
  runs). Header only; `VmBoard.io` (`runtime/vm/host.h`) names a board's.
- `platform/unix/iohelper_unix.c`: one pthread, FIFO, the wake after each
  job, a test delay, a failing start for tests.
- `runtime/vfs/exec_io.c`: a `VfsExecutor` over a helper with a fixed pool
  of `VFS_IO_BLOCKS` request blocks (board: one, about 4.4 KB), allocated
  at the first request and kept; `vfs_io_attach` / `vfs_io_attach_board`
  / `vfs_io_detach` (`vfs.h`).
- Per-mount mode: `VmMount.flags` (`VM_MOUNT_ASYNC`) and `VmMount.at`;
  `VfsState.sync[]` keeps a mount's calls on the VM thread while attached
  (`fs_builtin` dispatches with `sync_call`); `VfsState.file_cap` is the
  board's 4 open files, shared by the synchronous `vfs_open` (PSEUDO claims
  not counted).
- ReadFile into a pinned handle (server too): the result is made when the
  first piece gives the size (`bytes_make`, pinned with `bytes_retain`),
  each piece copied in on the VM thread, `bytes_adopt` + `bytes_release`
  at the end.
- Board sizes as `#ifndef` (`VFS_CHUNK`, `RF_FIRST`, `DIR_PIECE` in
  `vfs.h`); `read_at` for `lfs_be` (`lfs_be_at`) and `fat_be` (`fat_be_at`).
- `runtime/board/board_main.c`: attaches the board's asynchronous mounts
  after `vfs_init`, drains the helper after the run.
- gogo-sim / gogovm (built with `GOGO_FS_ASYNC=1` now): `/sd` is an
  asynchronous mount; `--io-helper step|thread|off` (default step) and
  `--io-delay-ms N` (test flags, `--help-all`).

Rulings:

- **Ruling: `iohelper.h` lives in `runtime/vm/`.** Header only, beside
  `host.h`, which names it; every runtime part (vfs, tls, ble, board) can
  include it without new include paths. — why: no code in the VM core,
  and no new directory on every build's include list.
- **Ruling: step mode is "no helper".** gogo-sim's `step` gives the board
  an `IoHelper` whose `start` and `submit` refuse, so every job runs
  inline in `io_submit`, exactly the firmware's path when its helper could
  not start. — why: one fallback path, tested by default.
- **Ruling: one request block on boards.** — why: one helper runs one
  request at a time; a second block would only let the VM prepare the next
  request meanwhile, for 4.4 KB of internal heap. A full pool is
  `VFS_X_AGAIN` (the owner-side FIFO), CLOSE requests use the existing
  pending-close list.
- **Ruling: the pinned ReadFile needs `bytes_adopt` before the release.**
  A collection while the result was only pinned (not in a register)
  clears its "reachable" mark, and `bytes_release` would then drop it
  although the register now holds it (found by
  `board_readfile_pieces_and_gc`).
- **Ruling: detach drains the helper twice.** Before `vfs_async_detach`
  (no job outlives its block) and after it (detach itself sends CLOSEs).
  A WriteFile cut between pieces by the VM's stop never reaches its target;
  its `<name>.tmp` may stay (as on a server domain's stop); the next
  WriteFile of that file replaces it.
- **Ruling (revised after review): the VM thread closes a `/sd` file only
  in detach, after the drain.** Everywhere else the last reference of an
  opened file is a request's, dropped on the helper. The out-of-memory
  fallback of `close_queue` (it closed the file on the VM thread, while
  the helper might be inside FatFs) is gone: when neither the executor nor
  the pending-close list has room, the slot keeps the file (`CLOSING |
  VFS_S_CLOSEQ`, counted in `owed`) and its close is sent when room comes
  back (`send_owed`, on the 2 ms retry). The slot table bounds them, so no
  preallocation is needed. A timed-out request's File, which has no slot
  left, is still dropped on the owner thread: server builds only (boards
  have no fs timeout). — why: FatFs's no-op locks need one caller at a
  time (`board_close_owed_without_memory`).
- **Ruling: `tools/vmsize.sh` grows by 4 bytes (34423 → 34427)** although
  the board VM core is unchanged: the script's roots are the names code
  outside `runtime/vm` uses, and `builtin.c` now names `bytes_adopt` and
  `bytes_release` (inside `#if GOGO_FS_ASYNC`, which the script does not
  evaluate). The StickS3 firmware (no async mount) links neither through
  `builtin.c`.
- **Ruling: `test_async.c` stays the server's.** Its cases assume a pool
  of several threads, timeouts and budgets; the board profile has its own
  suite (`test_board.c`) and runs `test_builtin.c` (the whole B_FS
  semantics) through the board executor.

Tests:

| Target | What |
|---|---|
| `make test-vfs-board` (+`-san`, `-tsan`) | the B_FS suite (`test_builtin.c`) and the vfs core through the board executor, with a helper thread and in step mode; `test_board.c`: `/sd` parks and `/flash` does not, cross-mount rename `BadPath`, the 4-file cap with WriteFile's claim outside it, a ReadFile of 6 pieces with a collection of the caller between pieces, the caller killed between ReadFile pieces (ASan), a ReadFile holding its slot (`TooMany`) and its path (`Busy` for a write open on FAT), one block: the second caller queues while the first is held and `/flash` is not behind it, detach with a job running; the helper: FIFO, a cancelled queued job, head-of-line delay, start retried, a job freed the moment it is DONE (2000 rounds, ASan / TSan) |
| `make test-vfs-async` (+`-san`, `-tsan`) | the server suite, unchanged, with the pinned ReadFile |
| `make test-sim-async` | every golden with files (fs, kv, ringlog, journal) on gogovm with `--io-helper thread` and with `--io-helper off`: the same outputs as the default (step) run |
| golden `fs_sd_nonblocking` | a WriteFile and a ReadFile on `/sd` with a 200 ms helper delay per request: a 10 ms ticker actor keeps running (`--io-helper off`: it does not) |
| `make test-fat` | `fat_be_at` reads at any offset |

## Phase 2: `/sd` on the helper in the Cardputer firmware (built, not run)

What was built:

- `platform/esp32s3/main/iohelper_esp.c`: the task `gogo_io` (core 0,
  priority 2, an 8192-byte stack: a start, not a measure; see the TODOs),
  created by `start`, an intrusive FIFO under
  a spinlock, the task notification, `platform_notify` after each job;
  `iohelper_esp_maybe_yield` (a job running 200 ms without blocking gives
  CPU0's idle a tick) called from `fs_fat.c`'s disk read;
  `iohelper_esp_stats` for `gogo device stats` (`io_jobs`, `io_max_us`,
  `io_stack_free`).
- `CONFIG_GOGO_IO_HELPER` (Kconfig, default **n**): `esp_board.io`; on the
  Cardputer with `/sd`, `GOGO_FS_ASYNC=1` with 4 KB pieces, one request
  block, an 8 KB ReadDir gather, one more event source; `esp_sd_mount`
  flagged `VM_MOUNT_ASYNC` with `fat_be_at`. `/flash` stays synchronous.
- For phase 5 (the `/flash` experiment, design section 9), ready to run
  on a board: `platform/esp32s3/examples/stallprobe` (a 1 ms probe actor's
  largest gap and p99 every 10 s beside a `/flash` or `/sd` writer;
  checked on gogo-sim: 2–6 ms gaps with `--io-helper thread`, half a
  second without), `platform/esp32s3/sdkconfig.flash-suspend`
  (`CONFIG_SPI_FLASH_AUTO_SUSPEND=y`, with the app-only flashing and the
  success criterion in its comment) and `CONFIG_GOGO_FLASH_ASYNC` (`/flash`
  on the helper, experiment only).
- `test_lfs`: `lfs_be_at` reads at any offset.
- Docs: known issues (the preemption entry's plan, storage),
  book 9 (storage), platform README (the switch).

Rulings:

- **Ruling: the switch defaults to n** (owner's ruling 4): releases keep
  today's firmware until the board tests below pass; the simulator and
  CI run every asynchronous path.
- **Ruling: the yield lives in the SD disk read**, the one place a long
  CPU-bound job (the first exFAT `Usage`'s bitmap scan) passes through
  often; other jobs block on DMA or semaphores.

## Phase 3: the TLS key exchange on the helper

What was built (`runtime/net/tls/tls.c`):

- `handshake()` hands a step that starts in `MBEDTLS_SSL_CLIENT_KEY_EXCHANGE`
  to the board's helper (`VmBoard.io`, started in `t_open` before the
  connection's memory) behind an offload bio (`WANT_WRITE` / `WANT_READ`,
  touching nothing); `drive()` clears `TS_KICK` first, skips the
  connection while `TS_OFFLOAD`, and takes the completion before it reads
  `t->c`; the completion restores the bio and sets `TS_KICK` (the record
  is in mbedTLS's buffer, TCP has none of it).
- A connection that ends during the step is a zombie: `t->c` NULL, still
  `ns->tls.conn` (a new `tls` open is refused meanwhile), freed by the
  completion. `TlsStats` gains `offloads` and `offload_max_us`.
- The board boot path takes completions once more after the final drain,
  so a zombie of a program that ended is freed too.
- Docs: known issues (TLS), book 17 (HTTPS).
- gogo-sim: with `--io-helper thread` and `--sim-clock`, simulated time
  follows real time while the helper works (`platform_unix_io_busy`), as
  a board's clock runs through a 0.3 s key exchange, instead of jumping
  to the next deadline (a handshake's 30 s limit passed in an instant).

Rulings:

- **Ruling: no `mbedtls_ssl_flush_output` before the hand-off.** It is not
  public in mbedTLS 4.1.1 (`ssl_misc.h`). The step is handed over only
  with nothing pending: `out_left == 0` (the step's own first flush is a
  no-op) and `tx_len == 0` (TCP holds no pointer into the output buffer).
  That holds after the server's flight unless the server asked for a
  client certificate (the empty Certificate's flush may still be pending):
  then the step runs on the VM, as without a helper.
- **Ruling: `offload_max_us` is the helper's measure of the job** (on the
  host it includes the test delay), else the step's own time.
- **Ruling: the Phase 0 byte-for-byte check is replaced.** Both mbedTLS
  ends would need a seeded RNG: the VM's through a test-only random hook
  in the shipped simulator, which a TLS stack should not have. Instead:
  the step-mode run (the hand-off done inline, the same code as with a
  thread) completes the same handshake and echo as before
  (`TestTLSOffloadStep`, and the whole `tests/net` suite in the default
  mode), and with `--io-helper off` (no hand-off) too.

Tests (`tests/net/tls_test.go`; `make test-io-thread` runs `tests/net` with
`--io-helper thread` and `off`; `make test-tls-asan` runs them on an ASan
gogovm, `make test-io-tsan` on a TSan one):

| Test | What |
|---|---|
| `TestTLSOffloadThread` | 300 ms per job on a helper thread: the handshake and an echo complete; one offload of >= 300 ms; the VM's longest slice < 300 ms; every TLS buffer freed |
| `TestTLSOffloadStep` | the default mode: one offload, the same handshake |
| `TestTLSOffloadOwnerExitsDuringStep` | the owner exits during a 1.5 s step: the zombie is freed, no buffer left, no handshake |
| `TestTLSOffloadCloseThenDial` | the port closed during the step, a new dial at once: refused (the zombie is the one connection) |
| `TestTLSOffloadPeerClosesDuringStep` | the server closes during the step: the FIN waits for it, the handshake ends with a Closed, no spinning (step count) |

## Phase 4: BLE open and close driven by events

What was built (`runtime/ble/ble.c`, `ble.h`; the HALs):

- The radio's start and stop are helper jobs (`job_start`, `job_stop`)
  driven by `kick` on the VM thread from Open, Close and the ble event
  source (now registered with the `BleHal` as its context, from the first
  Open until no port and no job are left).
- `BleHal.check` (Open's quick checks, `stopping` when a stop is pending)
  and `BleHal.clear` (values dropped, VM thread only, at Open and Close);
  `start` and `stop` no longer touch the values.
- Sessions: `port_gen` (VM) and `radio_gen` (jobs) under the HAL's lock;
  `ble_post` queues only while they match (`accepting`).
- The start job works on `job_cfg`, a copy taken at submit.
- A start that fails in a job: `port.Closed{Reason}` to the owner, the
  port inert. Without a helper (the job runs inside Open) the failure is
  still Open's error, as before.
- ESP: `hal_check` (provisioning, the RAM floor unless stopping),
  `hal_clear`, the start keeps its own floor check; the lock is created
  once by compare-and-swap (any task may lock first now). Unix and
  Windows: the same split (the unix socket path is checked in `check`).
- Docs: known issues (BLE), book 23 (Bluetooth), `lib/ble/ble.gg`.

Rulings:

- **Ruling: a desired-state loop, not a queue of commands.** `kick`
  compares what the open port wants (up, its session) with what the radio
  runs and submits at most one job; a finished job's result is taken
  first. — why: Close → Open → Close sequences need no bookkeeping beyond
  one job, and a stale session is stopped before the new one starts.
- **Ruling: no second lane for BLE.** One FIFO; the head-of-line delay is
  documented (known issues).

Tests:

| Target | What |
|---|---|
| `make test-ble` | the fake HAL with a helper run by hand: Open returns before the start job, SetValue kept, no events before the session; Close → Open → SetValue with the old stop pending keeps the value; a Disconnected of the old session posted during its stop never reaches the new port; the start job's config copy survives the next Open; a failed start is Open's error without a helper and a `port.Closed{IO}` with one |
| `tests/ble` | the socket phone, also with `--io-helper thread --io-delay-ms 50` (`make test-io-thread`, `test-io-tsan`) |

## Review fixes

- **Every `/sd` file is closed at exit.** With one request block, the
  boot path's one drain left the third and later queued closes in the
  pending-close list, never reaching `f_close` (FatFs flushes there):
  their data was lost. `gogo_board_main` now calls `vfs_io_detach` after
  the run (it drains, closes what is queued and what is still open, and
  drains again); gogo-sim runs the same path. Test:
  `board_exit_closes_every_file` (4 files open, second writes pending,
  owners killed: every file closed, the data there; thread and step).
- **The helper stack is 8 KB, not "measured" 6 KB.** The trim stays a
  board TODO; FreeRTOS's stack canary is on (ESP-IDF's default
  `CONFIG_FREERTOS_CHECK_STACKOVERFLOW_CANARY=y`, seen in the built
  `sdkconfig`; our `sdkconfig.defaults` does not set it).
- **A failed helper start is retried for `/sd` too**: `x_submit` calls
  `io_start` on every request (`board_start_retried`).
- **No close on the VM thread for want of memory**: the ruling above,
  revised (`board_close_owed_without_memory`).
- **The ble source is not removed inside its own drain**, and is not
  kept longer than needed (re-review). It is needed while a port is open
  or a start job runs (that radio must be stopped when it is done); a
  stop needs no one to take its completion (the next Open's kick does,
  the VM's exit drains the helper). So Close removes it at once, a stop
  queued or not; only when a start job's stop is sent from inside the
  drain is it marked (`src_drop`) and removed at the next kick outside a
  drain. Open registers it when it is not on this Vm's source list
  (checked on the list, not by a flag: `BleBoard` is board storage, and a
  later Vm of the process, even at the same address, starts with an empty
  list). Tests: `ble_async_source_freed`, `ble_async_source_second_vm`.
  Ruling (second re-review): in practice no kick outside a drain follows
  a Close made while the start job ran, so that marked source stays
  registered (one source slot, `pending` false) until the next Open
  reuses it or the Vm ends. Accepted: the case is rare, costs one slot
  and no events, and `src_on` keeps a later Vm correct.

## Verification (macOS)

- `make -k test`: all targets pass (including the new `test-vfs-board`,
  `test-sim-async`, `test-io-thread`).
- Sanitizers: `make test-vfs-board-san`, `test-vfs-async-san`,
  `CC=clang test-vfs-board-tsan`, `test-vfs-async-tsan`,
  `test-tls-asan` (tests/net and tests/dist on an ASan gogovm, the offload
  tests among them), `test-io-tsan` (the TLS and BLE suites and the goldens
  with files on a TSan gogovm with a helper thread: the owner's CI gate).
- Firmware (ESP-IDF v6.1.1 on this Mac, fresh build directories, both
  boards, `gogo.bin` bytes / VM core bytes from `platform/esp32s3/vmsize.sh`):

  | build | StickS3 | Cardputer ADV |
  |---|---|---|
  | origin/main b2ca3baa | 1301568 / 33995 | 1337408 / 33995 |
  | this work, helper off (default) | 1303200 / 33999 | 1339040 / 33999 |
  | `CONFIG_GOGO_IO_HELPER=y` | 1304000 / 33999 | 1352144 / 33995 |
  | helper + `GOGO_FLASH_ASYNC` + `sdkconfig.flash-suspend` (the experiment) | 1316480 / 33995 | — |

  The VM core moves by 4 bytes or not at all (target ≈ 0). The Cardputer
  with the helper is 13 KB larger: the non-blocking `B_FS` and the board
  executor. `tools/vmsize.sh` (the script's own measure): 34423 → 34427,
  see the phase 1 ruling.

## TODO: needs a board

- [board] B0 baselines on both boards: ECDHE ms, handshake total,
  `heap_min` with Wi-Fi + TLS (+ BLE open), BLE open/close ms with and
  without a phone, `/sd` call latencies (2 KB, 64 KB, WriteFile, exFAT
  Usage), stall-probe gaps during each, flash JEDEC IDs, `gogo_vm` stack
  high-water.
- [board] A firmware with `CONFIG_GOGO_IO_HELPER=y` boots on both boards;
  `io_stack_free` after every kind of job (FatFs with LFN and exFAT, PSA
  X25519 and P-256, `nimble_port_init`, the log lines); trim the 8192-byte
  stack only to high-water + 1 KB.
- [board] Cardputer `/sd`: the full `examples/sddemo` checklist with the
  helper; a ticker's max gap <= 10 ms during 64 KB writes and WriteFile;
  card pulled during a write; first exFAT `Usage` on a large card without
  a watchdog reset; 1 h write-Sync-read-back soak; helper round trip per
  piece.
- [board] TLS on both boards: https GET (X25519 and a P-256-only server);
  max gap during the handshake <= 60 ms; `offload_max_us` close to B0's
  ECDHE; handshake total within +10 %; 200 handshakes: `tls_mem` back to
  0, `heap_min` stable.
- [board] BLE: open and close with a phone connected: max gap <= 10 ms; 100
  open/close cycles without heap loss; the floor still refuses an open
  under pressure; `bleprov` unaffected.
- [board] Memory (design section 10): A/B firmware from one commit, the
  10-minute scenario on the Cardputer; `heap_min` within 12 KB of the
  switch off; largest free block stable.
- [board] Phase 5, `/flash`: the auto-suspend experiment of design section
  9 (chip IDs first; app-only flashing), with the pieces built for it:
  `platform/esp32s3/examples/stallprobe`, `sdkconfig.flash-suspend`,
  `CONFIG_GOGO_FLASH_ASYNC`; the task-level probe (`CONFIG_GOGO_STALL_PROBE`)
  is not written yet; then its outcome's action.
- Then: turn `CONFIG_GOGO_IO_HELPER` on by default and update the known
  issues.
