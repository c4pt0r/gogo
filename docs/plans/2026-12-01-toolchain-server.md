# Toolchain redesign, phases 3 to 5: record (2026-12-01)

Implements phases 3 (one server program, `gogo-server`), 4 (one host
runtime) and 5 (releases and names) of
[2026-12-01-cli-design.md](2026-12-01-cli-design.md), after phases 1
and 2 ([2026-12-01-toolchain.md](2026-12-01-toolchain.md)) and the
server's asynchronous file I/O
([2026-12-01-host-async-fs.md](2026-12-01-host-async-fs.md)).

## Phase 3: `gogo-server`

### What was built

- `platform/unix/server_main.c` is `gogo-server`, one binary for the v1
  star and peer mode, always built with the wide identity and, unless
  `make server PEER_TLS=0`, with OpenSSL. The mode is explicit:
  `--peer-config FILE` (peer mode, `security=mutual-tls` or
  `experimental-hmac` in FILE) or `--star`; neither or both is a usage
  error, as are the peer-only flags (`--limit` budget keys,
  `--peer-diag`, `--rebuild-on-usr1`) in the star. Subcommands
  `init-id DIR` and `limits [--limit KEY=VALUE]`, with `--init-peer-id`
  and `--print-limits` kept as their old spellings. `--workers` is
  accepted when it equals the domain count.
- Help per the design: one sentence, Usage, then Start, Cluster,
  Resources, Placement (Linux), Operations, Examples; `--limit KEY=VALUE`
  points to `gogo-server limits` and the reference instead of listing the
  19 keys. `--help-all` adds the maintainer flags (`--budget`,
  `--rebuild-on-usr1`, `--workers`) and the old names. `-h`, `-help`,
  `--help`, `help` print it and exit 0; `-name` is `--name`; a usage
  error is one line plus `Run 'gogo-server -h' for usage.`, exit 1. Every
  error is prefixed with the name the program was started by.
- `runtime/server/worker_posix.c`: the wide build serves both modes at
  run time (it required a peer config before): without `config->peer` it
  is the v1 star (shared v1 reactor, the node port's board, compact
  images only, `--max-actors` capped below the node links' PIDs:
  `server_domain_max_actors_for(config, peer)`); with one, peer mode as
  before (wide images only). The compact build of the same file (the C
  worker tests) is unchanged.
- Old names: `make server` links `gogoserver`, `gogopeer`,
  `gogopeer-tls` to `gogo-server`. argv[0] selects the old defaults
  (`gogoserver` = `--star`; `gogopeer-tls` refuses to start in a build
  without TLS) and each prints one deprecation line on stderr. Makefile
  targets `peer-server`, `peer-server-tls` build `server`.
- Every test environment variable (`GOGO_SERVER`, `GOGO_DIST_SERVER`,
  `GOGO_PEER_SERVER`, `GOGO_PEER_TLS_SERVER`) points at
  `build/gogo-server`; star tests pass `--star`. New tests:
  `tests/dist/server_cli_test.go` (help tiers, usage errors, `-x`, modes,
  subcommands and their old spellings, aliases, prefixes) in
  `make test-server-workers`, and `make test-server-notls` (a
  `PEER_TLS=0` build refuses `security=mutual-tls`; so does its
  `gogopeer-tls` name), part of `make test`. `tools/peerbench`,
  `tools/peersoak`, `tools/peer-capacity.sh` and
  `tools/peer-netns-faults.sh` run `gogo-server`.

### Rulings

Ruling: star (`--star`) images are built for target host with
`gogo build -actor-identity compact`, and that flag stays, as an Advanced
flag of `gogo build` (not hidden, no deprecation note on host). — The
star's programs use `gogo/resolve` (the worker and fs test programs
do), which is host only, so a board target cannot build them; a new
target for one legacy runtime would be a second meaning of "host". The
flag is explicit (no inference from the image or the server), the star
refuses a wide image naming this command, and libgogo, whose images are
compact too, needs the same thing. `-actor-identity wide` on a board
stays an error; the target's own identity is accepted with a note. —
Cost if wrong: if the star's images should come from a board target
after all, `COMPACT` in the Makefile becomes `--target sticks3` (7
lines), the star programs lose `gogo/resolve`, and the flag's help tier
and chapter 12's two sentences change.

Ruling: one binary runs both modes on a VM built with the wide identity;
the star simply never installs one. — The VM's wide build already keeps
compact semantics wherever `wide_state(vm)` is NULL (every
`GOGO_WIDE_IDENTITY` branch in runtime/vm tests it), and two VM builds
cannot be linked into one program (same symbols, different flags). The
whole v1 distribution suite (`make test-dist-server1`), the star worker
and fs tests pass on it unchanged. — Cost if wrong: a v1 behaviour that
differs between the wide and compact VM builds would show in the star
only; the old compact entry can be rebuilt from the same `server_main.c`
plus a `#if`, and the MCU and gogovm builds are not affected either way.

Ruling: every error exits 1 (usage, configuration, failure); the
reference said 2 for invalid arguments or configuration. — Design §5.3
makes a usage error 1; splitting configuration errors off as 2 would
keep a distinction no caller used (no test or tool read the status).
Recorded in known issues. — Cost if wrong: a script that told the two
apart by status; one line in `server_main.c`.

Ruling: `--limit` with a budget key, `--peer-diag` and
`--rebuild-on-usr1` are usage errors in the star; `limits` prints every
key in either mode. — In the star these did nothing before (the compact
build rejected the budget keys as unknown). — Cost: none known.

Ruling: `--workers` mismatches stay an error. — The design says "等于
domain 个数时静默，否则报错". The message says the flag is optional.

Ruling: the alias set is symlinks made by `make server`, not copies. —
argv[0] is the symlink's name; the release (phase 5) ships one binary.

### Sizes

`make vmsize`: 34423 B (unchanged; no VM core source changed).

## Phase 4: one host runtime

### What was built

- `gogo-server [flags] APP.ggb [args...]` is the local mode: one domain
  of a peer runtime of its own (an identity, an HMAC key and a listener
  on 127.0.0.1, ephemeral port, made in `$TMPDIR/gogo-server-*` and
  removed at the end), with the board ports a computer can emulate
  (`platform/unix/server_local.c`: the screen, GPIO, and the keyboard,
  battery, IMU, infrared, microphone and speaker simulations of
  `input_unix.c`, as gogovm has them), `--fs-root` (`/flash`, `/sd`),
  `--screen`, `--key` and the VM limit flags of `gogo run`. Its output is
  the program's (no domain prefix, no `server` lines), `sys.Config` reads
  `$GOGO_CONFIG` as gogovm does, `sys.Args` are the arguments after the
  image, and the exit status is gogovm's (main's status; 2 bad or board
  image; 3 missing requirement). SIGINT/SIGTERM stop the domain, clean
  up, and the process then dies by the signal.
- `runtime/server/worker_posix.c`: `ServerRuntimeConfig.local`
  (`ServerLocalPorts`: drivers added to the domain's board, attach/detach
  of their event source, an idle hook that feeds one input line, a
  poll fd, a config fallback), `ServerDomainConfig.args` (`"\0args"`),
  `ServerDomainStats.main_exited/main_code`. A local domain closes its
  posts, keeps running when main exits, and lists `/flash` and `/sd`
  even unmounted.
- `runtime/dist/peer/dispatch.c`: `PeerDispatchConfig.passive` (and
  `server_peer_bridge_passive`): a local domain does not stay alive for
  peers, so it ends when its actors can make no progress.
- `runtime/server/peer_bridge_posix.c`: after LEAVE with nothing left to
  flush the I/O loop no longer waits its 50 ms tick before ending (every
  peer-mode stop with no connection was 50 ms slower than needed).
- `gogo run` on host builds wide and runs `gogo-server`, found as the
  VM was ($GOGO_SERVER, next to gogo as `gogo-server` or
  `gogo-server-<os>-<arch>`, the repository's `build/gogo-server`);
  `gogo env` prints it as `runtime`. A board's `.ggb` is refused with the
  `gogo-sim` command. Target host provides exactly what the host runtime
  has (`hostProvides`); a requirement it lacks that a board has says
  "on this computer, build it for a board and run it in gogo-sim".
- `gogovm` is the board simulator: `gogo-sim --board B` for users;
  `gogovm` (the same binary) stays for the golden, dist, net and BLE
  tests, which test board semantics. Book and `examples/` programs that
  use the board's network stack carry a `sim` file (`run.sh`,
  `tools/examples.sh`) and run in `gogo-sim`.

### Rulings

Ruling: the host runtime has the board ports a computer can emulate:
screen, GPIO, keyboard, battery, IMU, infrared, microphone, speaker,
`/flash`, `/sd` (all of gogovm's stdin-scripted simulations), plus the
computer's TCP sockets, `gogo/resolve` and `gogo/peer`; not a board's
network stack (`netif`, `udp`, DHCP, DNS, SNTP, HTTP, TLS, `node`) nor
BLE. — The design lists "terminal screen, keys, GPIO emulation,
--fs-root, host tcp"; the other input simulations share one stdin reader
with keys and GPIO, so leaving them out would only break the book's
chapters 8, 15 and 16. The board's network stack cannot share the `tcp`
name with host sockets, and its programs are board programs; they run in
`gogo-sim` (11 book examples, 2 in `examples/`, marked `sim`). — Cost
if wrong: moving a port between the lists is one line of
`hostProvides` and one of `server_local.c`.

Ruling: local mode is a peer runtime with a generated identity, not a
runtime without the bridge. — `gogo/peer` needs the bridge, and wide
images need an installed identity, which only the bridge provides; a
bridge without a listener would change the peer network code. The cost
is measured (below) and the listener is loopback-only, HMAC with a
random key. — Cost if wrong: a few ms per run; the temporary directory
is left behind by `kill -9`.

Ruling: local mode's file calls are synchronous (no blocking pool), as
under gogovm and on a board. — With the pool, script input lines were
consumed while a file call was outstanding, which changed the order of
input and file I/O (book 16-record, 21-pipeline). — Cost if wrong: a
slow disk stops the program's actors during a call, as gogovm did.

Ruling: local mode's `--fs-root` directories are opened as gogovm opened
them (`fs_dir_open`, mounted as backends), without the server's
ownership and mode checks of `--fs`. — They are the program's own files,
as under `gogo run` before; a umask of 002 made the server check refuse
them on Linux. The sandbox (no symlinks, no escaping the root) is the
same. — Cost if wrong: a shared machine user could plant links in a
group-writable root, as with gogovm.

Ruling: local mode enables `gogo/code` (`GOGO_CONFIG_CODE_LOAD`), as
gogovm and the boards do; server domains keep it off as before.

Ruling: `gogo run` on host on Windows is an error naming the board
target. — The design keeps gogovm there, but no release has a Windows
gogovm (the release builds it for macOS and Linux only), so there was
nothing to keep. — Cost if wrong: a Windows gogovm build and a fallback
path in `runCmd`.

Ruling: the book's `06-memory-limit` output changes (main starts at 232
bytes, was 168): wide PIDs. The chapter shows 232 and says a board's is
168.

### Startup time (`gogo run`, hello world, macOS M-series, median of 30)

| | before (gogovm) | after (gogo-server) |
|---|---|---|
| runtime alone on a `.ggb` | 1.9 ms (`gogovm`) | 5.5 ms (`gogo-server app.ggb`) |
| `gogo run hello.gg` (build + run) | 6.9 ms | 10.8 ms |
| `gogo run hello.ggb` | refused (wide image) | 9.8 ms |

Of the 3.6 ms: loading OpenSSL ~0.9 ms, the identity, key and listener
~1 ms, the bridge and pool threads and the domain thread the rest. The
first version took 60 ms: the controller polled every 5 ms (now 1 ms)
and the bridge's stop waited its 50 ms tick (fixed above).

## Phase 5: releases and names

### What was built

- `tools/release.sh server DIR [OS/ARCH...]` builds `gogo-server-<os>-<arch>`
  for darwin/linux on amd64/arm64 with OpenSSL 3.5.4 built from source for
  each target (`no-shared`, checksum pinned) and linked statically; the C
  library stays the system's. `tools/release.sh vm` now writes
  `gogo-sim-<os>-<arch>` and, for one release, the same file as
  `gogovm-<os>-<arch>`. The full release builds both, best-effort.
- `.github/workflows/release.yml`: a `server` job (macOS: both CPUs with
  clang -arch; Linux on ubuntu-22.04: amd64 natively, arm64 with the Debian
  cross compiler) runs each binary on a host program (Rosetta, qemu), then
  for the native one `gogo run` from next to gogo and
  `tools/server-smoke.sh`: two processes with certificates from a
  throwaway CA, the counter client Calls the store over mutual TLS. The
  `vm` job tests `gogo-sim --board sticks3` on a board image. The release
  job needs both and reports missing assets in its summary.
- `install.sh` installs `gogo`, `gogo-server` and `gogo-sim`; a missing
  `gogo-server` or `gogo-sim` warns, as gogovm did.
- `gogo` finds `gogo-server` as it found the VM (phase 4).
- Docs: every book chapter, README, FAQ, design, known issues, the site,
  example READMEs and server docs say `gogo-server` / `gogo-sim`; the old
  names (gogoserver, gogopeer, gogopeer-tls, the gogovm asset,
  `--init-peer-id`, `--print-limits`, `peer-server[-tls]`) are described
  in one place: book chapter 12 (gogo-server, "Old names") and the known
  issues ("Deprecated, removed in the next release"). `build/gogovm` stays
  the tests' name of the simulator binary (maintainer docs only).

### Rulings

Ruling: OpenSSL is built from source in the release, not taken from the
runner. — macOS runners have one CPU's Homebrew OpenSSL (and no static
x86_64 one); Linux arm64 would need a multiarch libssl. One recipe
(`openssl_static`) covers the four targets the same way, and the version
is pinned with its checksum. — Cost if wrong: ~3 minutes per target per
release run; bumping OpenSSL is two lines.

Ruling: Linux gogo-server links glibc dynamically (built on ubuntu-22.04)
while gogo-sim stays fully static. — A static glibc's resolver cannot
load NSS modules, and gogo-server's `resolve` port is getaddrinfo; 22.04's
glibc 2.35 runs on most current distributions. — Cost if wrong: a distro
older than glibc 2.35 cannot run the release gogo-server (build it from
source).

Ruling: the mTLS smoke test is a script (`tools/server-smoke.sh`) rather
than inline YAML, so it runs the same on a developer's machine. It needs
OpenSSL 3's command line (Homebrew's on macOS).

Ruling: the release keeps `gogovm-<os>-<arch>` (a copy of gogo-sim) for
one release; install.sh does not install it. — A gogo before this release
looks for gogovm next to itself; the new install.sh installs the new
names only.
