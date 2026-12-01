# Toolchain redesign, phases 1 and 2: record (2026-12-01)

Implements phases 1 (help and conventions) and 2 (targets) of
[2026-12-01-cli-design.md](2026-12-01-cli-design.md), as revised the same
day: no runner, no `gogo sim` subcommand, `gogo-sim` a separate tool,
`gogo-font` moved to `tools/fontgen`, the three help tiers of §5.1.
Phases 3 to 5 (the `gogo-server` merge, the host runtime, releases) are
not part of this work.

## What was built

- `gogo` help: overview grouped Develop / Boards / Other (`dis` last under
  Other), per-command help with everyday flags, Examples, an Advanced
  section; maintainer/test flags and operations only with `--help-all` or
  `gogo help -all <cmd>`; `gogo help target`; did-you-mean for commands,
  help topics and target names. A test checks every flag has a tier and
  shows only where its tier says.
- `gogovm`: `-h -help --help help` exit 0, `-x` as `--x`, one-line usage
  errors with `Run 'gogovm -h' for usage.` (exit 1), tiers with
  `--help-all`, "not a gogo image" instead of "size is not a multiple
  of 4". `--board sticks3|cardputer` (board parameter defaults, no
  hardware the board lacks). `make vm` also builds `gogo-sim`, the same
  binary, which requires `--board` and names itself in help and errors.
- `tools/fontgen` (was `cmd/gogo-font`), §5 help conventions.
- Targets: `gogo.toml` (`target`, `port`, `[vm]`), `--target` on run,
  build, info, env, flash; upward search to the repository root or
  `$HOME`; `gogo env` prints target, source, port and what `gogo run`
  does. Identity follows the target (host wide, boards compact).
- Compile-time checks: `//gogo:targets` (new compiler directive; on
  `gogo/peer`, `gogo/resolve`: host), and the target's provides
  (`fwBoards`/`fwFeatures` for boards; host: all of them plus
  `peer`, `resolve`) against `compiler.RequirementSources`; only for
  packages the image uses (`compiler.UsedPackages`).
- `gogo run` on a board: build, flash (`flashImage`, shared with
  `gogo flash`), monitor from boot until `gogo: vm exited`, `-timeout`
  or Ctrl-C; port from `-port`, gogo.toml, else detection.

## Rulings

Ruling: `gogo build` (and `gogo info`) for target host builds the wide
identity now; `gogo run` on host compiles compact for gogovm. — The design
makes host wide (the server runtime's identity, and what chapter 24's
plain `gogo build` must produce), but gogovm has no wide identity until
phase 4, and every existing `gogo run` must keep working. So `gogo run`
keeps today's behaviour for host programs; a program that uses the
server-only packages is told to build it and run it with gogopeer, and a
wide `.ggb` given to `gogo run` or `gogo flash` is refused with the right
command. — Cost if wrong: `gogo build x && gogo run x.ggb` and modules
built by plain `gogo build` for a host program under `gogo run` stop
working until phase 4; the alternative (host compact until phase 4)
would need a second way to ask for wide, which the design removed.
Revisiting is one line in `build` (the identity) plus docs.

Ruling: hot-load modules for a program run with `gogo run` on host are
built with a board target (`--target sticks3`). — They must be compact
while gogovm runs host programs; a board target is the public way to say
compact. — Cost if wrong: chapter 14, examples/hotload, the two test
scripts change back to plain `gogo build` in phase 4.

Ruling: `-actor-identity compact` on host is accepted (hidden, with a
note), `-actor-identity wide` on a board is an error. — The compact host
runtimes (gogovm directly, libgogo, the v1 star server gogoserver) have no
target of their own until phases 3/4; the Makefile's test images for them
use `COMPACT = -actor-identity compact`. Only wide-on-a-board truly
contradicts. — Cost if wrong: if phase 3 decides star images come from a
board target, `COMPACT` becomes `--target sticks3` in 7 Makefile lines.

Ruling: libgogo images in the docs come from a board target (chapter 18
builds `examples/many_idle`, whose gogo.toml names the StickS3). — libgogo
runs compact images by default. — Cost if wrong: a few doc lines.

Ruling: host-only packages are declared with a new `//gogo:targets`
directive, not through requirements. — `gogo/peer` and `gogo/resolve`
are `//gogo:optional` (absence is a clean runtime failure), so they record
no requirement to check; a direct declaration is the package saying which
targets it supports. Hardware is still checked through requirements and
provides. — Cost if wrong: small; the directive is recorded only.

Ruling: the check counts packages the image uses, not imports. —
`gogo/node` imports `gogo/peer` for its wide facade only; an import-based
check would reject every board program using `gogo/node`. — Cost if
wrong: none known; an import-only use compiles to nothing.

Ruling: requirement names no target knows (a driver component's board
port, an embedding host's port) are not checked. — The firmware or host
checks them at load, as before.

Ruling: `gogo flash` of source needs a board target; of a `.ggb`, any
compact image. — "No inference": flash cannot guess the board. — Cost:
`gogo flash dir` without gogo.toml now says to name the board.

Ruling: the book's examples (`docs/book/examples/`) get no `gogo.toml`.
— They are host-simulated by design (each is checked by `run.sh` under
`gogo run` on this computer); the chapters say `gogo run --target sticks3`
where they put one on a board. Examples under `examples/` and
`platform/esp32s3/examples/` that are made for a board do carry one.

Ruling: gogo.toml `[vm]` keys are the vm.* config key names
(`actor_memory`, `memory`, `max_actors`, `max_ports`, `handles`) plus
`max_links` (node.max_links); host only (a board target refuses them and
points at `gogo config set vm.<key>`). Values must be quoted.

Ruling: `gogo run` on a board resets the board after flashing to capture
from boot (`monitor -reset`) and stops at the firmware's `gogo: vm
exited` line; no timeout by default.

## For later phases

- `platform/unix/server_main.c` still says "build it with 'gogo build
  -actor-identity wide'" (not touched here: phase 3 owns that file); it
  should say plain `gogo build`.
- Phase 3: decide whether star (`--star`) images come from a board target
  or host; then drop `COMPACT` from the Makefile and the hidden
  `-actor-identity`.
- Phase 4: when `gogo run` on host uses the server runtime, compile host
  programs wide in `gogo run`, drop the gogopeer pointer in
  `checkTarget`, and build modules with plain `gogo build`.
- Phase 5: release `gogo-sim-<os>-<arch>` (a copy of gogovm) and install
  it in `install.sh`; today `make vm` builds it locally only.

## Sizes

`make vmsize`: 34423 B before and after (VM core unchanged).
