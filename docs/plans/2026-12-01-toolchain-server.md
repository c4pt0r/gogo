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
