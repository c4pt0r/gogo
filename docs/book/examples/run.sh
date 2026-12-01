#!/bin/sh
# Runs every book example on this computer (gogo run, or gogo-sim for a board
# program) and compares its output with the
# files next to it:
#
#   expected.out   stdout, byte for byte
#   expected.err   stderr, byte for byte (missing: stderr must be empty)
#   input          fed to stdin (gpio / kbd / power script)
#   fsroot         present: run with --fs-root on a fresh temp directory
#                  (a line "sd" also creates the /sd directory)
#   mods/<name>/   present: each is built as a module into <fs root>/flash/<name>.ggb
#                  for target host, as the program (implies an fs root, like fsroot)
#   config         used as the config store ($GOGO_CONFIG)
#   sim            a board program (one that uses the board's network stack,
#                  which the host does not have): built for the board the
#                  file names (then gogo-sim flags, if any) and run in
#                  gogo-sim --board <board> ($GOGO_SIM,
#                  build/gogo-sim), as the chapter shows, instead of gogo run
#   compile-fails  present: the program must NOT compile; the compiler's
#                  message is compared with expected.err
#   phone          present: a BLE example, whose phone side is a script that
#                  tests/ble plays over gogovm's socket (make test-go): skipped here
#   app/           a program of several packages: built and run from app/
#                  (the build root, so its imports start with app/) when the
#                  example directory itself has no .gg files
#   peer           a server program (chapter 24): built with plain
#                  gogo build for target host (the wide identity), then
#                  this sh script runs it in
#                  gogo-server in a fresh directory, with $GOGO_SERVER, $IMAGE
#                  (the built program) and $PEER_LIB (peerlib.sh); the
#                  script's stdout and stderr are compared as above.
#                  Built only when there is no gogo-server.
#
# Usage: docs/book/examples/run.sh [name...]   (from anywhere in the repo)
# Needs build/gogo, build/gogo-server and build/gogo-sim (make vm server;
# go build -o build/gogo ./cmd/gogo), or the gogo named by $GOGO_CMD and
# the others by $GOGO_SERVER and $GOGO_SIM (make test-book passes its build's).
set -u
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
gogo="${GOGO_CMD:-$repo/build/gogo}"
[ -x "$gogo" ] || { echo "$gogo missing: go build -o build/gogo ./cmd/gogo" >&2; exit 2; }
server="${GOGO_SERVER:-$repo/build/gogo-server}"
sim="${GOGO_SIM:-$repo/build/gogo-sim}"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
pass=0; fail=0
if [ $# -gt 0 ]; then names="$*"; else names=$(cd "$here" && ls -d */ | tr -d /); fi
for name in $names; do
    d="$here/$name"
    src="$d"
    ls "$d"/*.gg >/dev/null 2>&1 || src="$d/app"
    ls "$src"/*.gg >/dev/null 2>&1 || continue
    if [ -f "$d/phone" ]; then echo "skip $name (tests/ble plays its phone)"; continue; fi
    out="$tmp/$name.out"; err="$tmp/$name.err"
    if [ -f "$d/compile-fails" ]; then
        if (cd "$src" && "$gogo" build . -o "$tmp/$name.ggb") >"$out" 2>"$err"; then
            echo "FAIL $name: compiled, but should not"; fail=$((fail+1)); continue
        fi
        : >"$out"
    elif [ -f "$d/peer" ]; then
        img="$tmp/$name.ggb"
        if ! (cd "$src" && "$gogo" build . -o "$img") >"$err" 2>&1; then
            echo "FAIL $name: does not build"; cat "$err"; fail=$((fail+1)); continue
        fi
        if [ ! -x "$server" ]; then
            echo "skip $name (built; no gogo-server: make server)"; pass=$((pass+1)); continue
        fi
        work="$tmp/$name.peer"; mkdir -p "$work"
        (cd "$work" && GOGO_SERVER="$server" IMAGE="$img" PEER_LIB="$here/peerlib.sh" sh "$d/peer" </dev/null >"$out" 2>"$err")
        code=$?
        if [ $code -ne 0 ]; then
            echo "FAIL $name: exit status $code"; cat "$err"; fail=$((fail+1)); continue
        fi
    else
        args=""
        if [ -f "$d/fsroot" ] || [ -d "$d/mods" ]; then
            root="$tmp/$name.fs"; mkdir -p "$root"
            [ -f "$d/fsroot" ] && grep -qw sd "$d/fsroot" && mkdir -p "$root/sd"
            if [ -d "$d/mods" ]; then
                mkdir -p "$root/flash"
                for m in "$d"/mods/*/; do
                    mn=$(basename "$m")
                    (cd "$m" && "$gogo" build . -o "$root/flash/$mn.ggb") || { echo "FAIL $name: module $mn"; fail=$((fail+1)); continue 2; }
                done
            fi
            args="--fs-root $root"
        fi
        cfg="$tmp/no-config"
        [ -f "$d/config" ] && cfg="$d/config"
        stdin=/dev/null
        [ -f "$d/input" ] && stdin="$d/input"
        if [ -f "$d/sim" ]; then
            simargs=$(cat "$d/sim"); board=${simargs%% *}; simflags=${simargs#"$board"}
            if ! (cd "$src" && GOGOPATH= "$gogo" build --target "$board" . -o "$tmp/$name.ggb") >"$err" 2>&1; then
                echo "FAIL $name: does not build for $board"; cat "$err"; fail=$((fail+1)); continue
            fi
            (cd "$src" && GOGO_CONFIG="$cfg" "$sim" --board "$board" $simflags $args "$tmp/$name.ggb" <"$stdin" >"$out" 2>"$err")
        else
            (cd "$src" && GOGO_CONFIG="$cfg" GOGOPATH= "$gogo" run --target host $args . <"$stdin" >"$out" 2>"$err")
        fi
        code=$?
        if [ $code -ne 0 ]; then
            echo "FAIL $name: exit status $code"; cat "$err"; fail=$((fail+1)); continue
        fi
    fi
    if [ "${RECORD:-}" = 1 ]; then   # maintainers: RECORD=1 run.sh name rewrites the expected files
        cp "$out" "$d/expected.out"
        if [ -s "$err" ]; then cp "$err" "$d/expected.err"; else rm -f "$d/expected.err"; fi
        [ -s "$d/expected.out" ] || rm -f "$d/expected.out"
    fi
    ok=1
    cmp -s "$out" "$d/expected.out" 2>/dev/null || { [ ! -f "$d/expected.out" ] && [ ! -s "$out" ]; } || ok=0
    if [ -f "$d/expected.err" ]; then cmp -s "$err" "$d/expected.err" || ok=0
    elif [ -s "$err" ]; then ok=0; fi
    if [ $ok = 1 ]; then pass=$((pass+1)); echo "ok   $name"
    else
        fail=$((fail+1)); echo "FAIL $name"
        echo "--- stdout"; cat "$out"; echo "--- stderr"; cat "$err"
    fi
done
echo "$pass passed, $fail failed"
[ $fail = 0 ]
