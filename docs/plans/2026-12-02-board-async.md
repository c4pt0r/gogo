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
- **Ruling: the VM thread may still close a `/sd` file in two places**:
  the out-of-memory fallback of `close_queue` and detach (after the
  drain). Everywhere else the last reference of an opened file is a
  request's, dropped on the helper. — why: FatFs's no-op locks need one
  caller at a time; both places run only with the helper idle or in a
  case that has never been seen (no VM memory for an 8-byte list).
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
  priority 2, 6144-byte stack), created by `start`, an intrusive FIFO under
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

