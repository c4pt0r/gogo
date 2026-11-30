# Compatibility gates (work package 11, item 1)

Status: done for the item "v1 full regression, MCU builds/image-size gates
and host single-worker fallback". Baseline: `e3c625a6` (dist P1, the last
commit before the peer runtime; peer work starts at `284d023b`). Compared
tree: main `683b395f` plus the fixes below. The 11 performance, fault,
24-hour and capacity gates are separate and not covered here.

## Fixes

| Commit | Change |
|---|---|
| `d4eb4a2e` compiler | Compact images no longer carry the wide profile: on-demand library files give a struct type a row only where kept code uses it, and a function ending in a profile `if` whose selected branch returns gets no unreachable `return nil` tail. Before, every compact program importing `gogo/node` carried all of `gogo/peer`'s types (19 rows, ~760 bytes per image) through `node/peer.gg`. |
| `c5e9486b` server | A `gogoserver` domain ends when `gogovm` would: the worker closes posts after start, so a registered name no longer keeps a domain alive (libgogo's rule for hosts that post; the server never posts). Before, a v1 board domain whose node link ended never finished. `gogopeer` keeps the embedding rule. |
| `1172b018` tests | `make test-dist-server1` (CI), `make test-dist-compat`, a `gogopeer` refusal check for v1 images. |
| `346b6fd2` tests | The TestStar flake (below). |
| `9f8f9bef` tests | A TestSlowReaderEndsLink stall with the reactor (below). |
| `62e3541f` tests | `dial` reports why a handshake read returned nothing. |
| `2d9f50c1` compiler | Review fix to `d4eb4a2e`: a kept struct's field types (embedded or not, in arrays, slices, maps, pointers) keep their rows, and `rebuild` falls back to `typeIndex`. Before, a promoted or nested field path through an on-demand type main never names failed to compile ("struct type Stats has no index"), and a node silently dropped a message holding such a nested struct (no row to decode it by). Tests: `compiler` TestOnDemandFieldTypeRows (both profiles), golden `ondemand_fields` (gogovm and gogovm_mcu), `tests/dist` TestNestedOnDemandStruct; each fails without the fix. |

## 1. v1 regression

No Makefile target or CI step that existed at `e3c625a6` was removed
(target list and `test.yml` compared). Changes to old v1 tests since the
baseline: `TestSlowReaderKeepsLink` became `TestSlowReaderEndsLink`
(`206cae4e`, `1631071d`): it had not been updated for `e3c625a6`'s own
fail-closed rule (a frame the server cannot queue ends the link). The
carrier unit test follows hostnet's move of its globals into per-VM state;
the dist harness gained stderr capture for sanitizer diagnostics. Neither
weakens a check.

| Check | macOS (arm64, this machine) | Linux (workstation, Ryzen 9 9950X, Go 1.27.1) |
|---|---|---|
| `make test` (C/Go/MCU-configured tests, lint, examples, book, site, embed, sizes, check32) at main | pass | pass |
| `make test` at the branch head (`1172b018`) | pass | pass |
| `make test-dist-reactor` | pass | pass |
| `make test-dist-server1` | pass | pass |
| `make test-server-workers`, `test-workers-san`, `CC=clang test-workers-tsan` | pass (12 C groups + 2 Go) | pass |
| `make test-peer-worker test-peer-server test-peer-server-tls` (wide images from the changed compiler) | pass | `test-peer-server` pass (the others not run) |
| `make check32` | in `make test` | pass |

Timing-sensitive dist tests, each 20 times on 2 CPUs (`taskset -c 0,1`,
`dist.test -test.count=20`) on Linux:

- main, whole `tests/dist` package with `GOGO_VM` and `GOGO_VM_MCU`:
  42 tests x 20 = 840 passes, 0 failures (the 12 tests that need
  server/peer environment variables skipped).

### Flakes found and their causes

The 20x loops at the branch head (before the last two commits) failed:
TestStar 3/200 (one-worker server), 1/140 (reactor) and 5/20 star runs of
the cross-version test (old and new nodes alike); TestSlowReaderEndsLink
2/20 with the reactor. The plain 20x run of main had passed 20/20, so the
rates are low but not specific to any build.

- **TestStar** (`346b6fd2`, the Linux CI flake): board_a printed
  `nodes 1` instead of `nodes 2` right after Connect. Connect returns when
  the board's own link is up; the server announces the boards already
  there (F_NODEUP, `runtime/dist/dist.c` `n_open`) only after it has opened
  its side, so b's announcement may arrive just after Connect returns. The
  book (20.3) promises no more. Not a protocol regression: old nodes do the
  same. board_a now reads `node.Nodes` until it lists 2 (2 s bound).
- **TestSlowReaderEndsLink** (`9f8f9bef`): the test shrank the client's
  receive buffer with `SetReadBuffer(4096)` after connecting. The window
  already advertised was larger than the new buffer, so the kernel dropped
  in-window answer segments, and with them the server's window updates.
  `ss -tmi` at the stall: client receive memory 8006/8192, 4 MB of requests
  unsent and 100% receive-window limited; server receive queue empty,
  ~0.7 MB of answers unsent, retransmit backoff 6 (12.8 s). The server's
  per-connection queue never filled, so it never ended the link within the
  15 s wait. It shows when the server reads slower than the client writes
  (the reactor on 2 CPUs). `dialBuffer` now sets `SO_RCVBUF` before
  connect. No sleep was added; neither fix changes runtime code.

After the fixes (`9f8f9bef`), Linux, `taskset -c 0,1`, `dist.test
-test.count=20` over the whole package, 0 failures in every mode:

| Mode | Passes |
|---|---|
| plain `GOGO_VM` + `GOGO_VM_MCU` | 840 (42 tests x 20) |
| `GOGO_DIST_REACTOR=1` | 840 |
| `GOGO_DIST_SERVER` (one-worker gogoserver) | 840 |
| cross-version (`^TestCrossVersion`) | 40 |
| reactor, TestStar + TestSlowReaderEndsLink x200 | 400 |

macOS, TestStar/TestServerLost/TestSlowReaderEndsLink x50 per mode: plain
150/150, one-worker server 150/150, reactor 149/150. The one reactor
failure was an empty handshake challenge on dial (server listening, no
connection seen), not reproduced in 450 further runs; `dial` gave no read
error to go on, so `62e3541f` makes it report the read error and buffered
bytes. Cause unknown; recorded as open.

## 2. MCU builds and image sizes

ESP-IDF 6.1 (`~/esp/esp-idf`), built with `tools/release.sh firmware`'s
arguments into scratch build directories; nothing was flashed. Both
revisions from `git archive`, so both report version `dev`.

| | StickS3 `e3c625a6` | StickS3 main | Cardputer `e3c625a6` | Cardputer main |
|---|---|---|---|---|
| `gogo.bin` | 1,301,216 (0x13dae0) | 1,301,568 (0x13dc40) | 1,337,056 (0x1466e0) | 1,337,408 (0x146840) |
| Flash code `.text` | 798,724 | 799,040 (+316) | 828,788 | 829,104 (+316) |
| Flash data `.rodata` | 387,604 | 387,636 (+32) | 397,744 | 397,776 (+32) |
| DIRAM total (IRAM `.text` + `.data` + `.bss` + vectors) | 150,145 | 150,145 (0) | 147,051 | 147,051 (0) |
| VM code in `gogo.map` (`platform/esp32s3/vmsize.sh`) | 33,703 | 33,995 (+292) | 33,703 | 33,995 (+292) |

IRAM, DRAM and RTC memory are byte-identical; the app grows by 352 bytes
(0.03%) of flash. The firmware links no server or peer code: no
`runtime/server`, `runtime/dist/peer`, `peer_*`, `server_*` or `wide_*`
symbol is in either map; `wide.c` compiles to an empty object
(`GOGO_WIDE_IDENTITY` is 0); `dist_carried_pending_take` (hostnet's reactor
handoff) is discarded by `--gc-sections`.

`make vmsize` (`tools/vmsize.sh`, linked with the firmware flags):

| Library | `e3c625a6` | main | |
|---|---|---|---|
| VM core | 34,063 (63 roots, 5,976 lines) | 34,423 (72 roots, 6,552 lines) | +360, limit 65,536 (52%) |
| VM core, `--no-float` | 32,667 | 33,015 | +348 |
| net | 12,515 | 12,523 | +8 |
| dist (`node` port) | 12,314 | 12,418 | +104 (firmware: +11, the rest is `dist_carried_pending_take`, a root here, dropped on the board) |
| vfs / screen / floatlib / tls | 4,959 / 4,860 / 7,741 / 96,734 | same | 0 |
| fixed state: net / vfs / dist / screen / floatlib | 3,720 / 324 / 0 / 0 / 0 | same | 0 |

Measured at each commit that touched `runtime/vm` since the baseline
(`284d023b`, `0c5e5d4d`, `495384cc`, `6a533fc5`): the whole +360 comes
from `284d023b` ("fixed-shard foundations and peer Actor messaging"); the
later wide-identity commits are entirely under `GOGO_WIDE_IDENTITY` and add
nothing. Per object in the StickS3 map (bytes): interp +101, signals +62,
heap +47, module +39, actor +18, names +10, port +8, timer +3, evq +4,
dist +11, net ports +7, tcp -4, ble +6, merged strings +27. What they are:

- Ref serial exhaustion fails closed (`R_SYSTEM_LIMIT`, "system_limit"):
  `heap_new_ref` refuses when `next_ref` wrapped or passes an identity
  policy's `ref_max`; the reason is carried through `actor_new_in_reason`,
  `vm_spawn_fn`, Call, MakeRef, Monitor and SendAfter (interp, heap,
  signals, timer, actor).
- The optional `VmIdentity` policy hook (NULL on boards): `actor_free`
  calls `released`, `vm_set_max_ports` and `node`'s `n_open` refuse while a
  policy owns the VM (actor, port, dist).
- Stale-handle fixes that apply to compact VMs too: a dead registrant
  loses its authority to unregister names it gave to other actors
  (generation wrap, names); a SendAfter to an already dead target can
  never reach a later actor in that slot (timer); a cleared net
  subscriber's owed bit (net ports).
- Profile seams that are no-ops in compact builds but are not fully
  folded by `-Os`: PID boxing/RELOAD after Spawn and Self, `pid_native`
  and `pid_msg_*` sizing in port, net, ble, audio and stream messages, the
  `from_obj` parameter and `node_words(vm, ...)` in signals, the
  `wide_identity` requirement refusal in module (a board must refuse a 15.9
  image by name), the event generation accessor in ports (interp, signals,
  module, port, evq, ble, tcp).

None of this is server or peer code; removing it would mean forking the
compact VM core from the host's. It is kept and recorded here.

`make check32` (32-bit ARM syntax check of the VM core with clang) passes.

Bytecode images: every program in `tests/dist/progs`, `examples/` and
`tests/golden` was compiled with the `e3c625a6` CLI and with the branch.
227 images are byte-identical (228 with the later `ondemand_fields`
golden); the 18 that import `gogo/node` (19 with `odrx`) differ only
by gogo/node's internal agent type, renamed `node.peer` to `node.starPeer`
(the package now imports `gogo/peer`; gogo has no import aliases): 4 bytes
(8 in two images, by string padding), identical disassembly up to that
name and the constant offsets after it (every other differing
disassembly line is a `LOADK` of a shifted constant offset; rechecked after
the review fix). All are still minor 15.7. Before
`d4eb4a2e` they were ~760 bytes larger (2.3% of `tests/dist/progs/server`).

## 3. Host single-worker fallback

`make test-dist-server1` sets `GOGO_DIST_SERVER`: every `tests/dist` node
that runs on a plain `gogovm --host-net` (no VM flags, no program
arguments) runs instead as `gogoserver --workers 1 --domain 1:IMAGE
--config 1:FILE`, the harness dropping the `[domain 1/1] ` line prefix.
That covers the servers and boards of TestStar, TestServerLost, the
restart, frame, codec, handshake, relay, busy and many-boards tests. Nodes
that take VM flags (`--max-links`, `--no-host-net`, `--without`) or program
arguments (TestNodeHello's `examples/nodehello`, the scale tests' clients)
and `GOGO_VM_MCU` boards stay on their VMs. All pass on macOS and Linux (see above). It found the domain
lifecycle difference fixed in `c5e9486b`; `test_worker` covers it in C
(`named_done`).

`gogopeer` does not run v1 images at all, by design: it refuses one at
startup (`domain N image does not require wide_identity`), now checked in
`TestPeerWorkersCLI` with one worker.

## 4. v1 wire compatibility across versions

`make test-dist-compat` builds `COMPAT_REV` (default `e3c625a6`) from `git
archive` under `build/compat` and runs, with each node's image built by
its own release's compiler and libraries:

| Test | Server | Boards | macOS | Linux |
|---|---|---|---|---|
| TestCrossVersionStar | e3c625a6 gogovm | new gogovm | pass | pass |
| | new gogovm | e3c625a6 gogovm | pass | pass |
| | new gogovm | e3c625a6 gogovm_mcu | pass | pass |
| | e3c625a6 gogovm | new gogovm_mcu | pass | pass |
| TestCrossVersionServerLost | old / new | new / old | pass | pass |

TestStar's scenario is unchanged: remote Send/Call, own types by name, a
slice, Monitor/Link with exit codes, the value that may not leave its node,
the relay between boards, a refused token and a lost board. The v1 star
protocol is unchanged between the releases; an old board and a new server
(and the reverse) interoperate. The target needs the revision in the
clone, so CI (shallow checkout) does not run it.

## Not done

- No hardware run: nothing was flashed (as asked); the firmware numbers are
  from builds only.
- `test-dist-compat` is not in CI (needs full history); run it before a
  release.
- One macOS reactor dial failure (empty challenge, about 1 in 500) is
  unexplained; the test now reports the read error when it recurs.
- Linux ran `test-peer-server` but not `test-peer-worker` /
  `test-peer-server-tls` after the compiler change (macOS ran all three).
