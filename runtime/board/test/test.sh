#!/bin/sh
# Board ports (runtime/board/board_ports.c) on a gogovm built with the
# test drivers in ports/ (`make test-board-ports`):
#   - registration in name order; both of two ports of one name, a board driver's name
#     and a name too long refused, each with a boot line (--provides, stderr);
#   - a driver's refusal code reaching port.Open;
#   - events posted from another thread (gogo_poster_port_post), all in order;
#   - closes that nest (a pair whose ends close each other).
# Usage: runtime/board/test/test.sh BUILD   (from the repository root)
set -u
B=${1:-build}
D=runtime/board/test
VM=$B/board-ports/gogovm
T=$B/board-ports/run
rm -rf "$T"; mkdir -p "$T"
fail=0

printf 'test.beta\ntest.burst\ntest.pair\ntest.refuser\ntest.ticker\ntest.zeta\n' > "$T/provides.want"
"$VM" --provides | tail -6 > "$T/provides"
if cmp -s "$T/provides.want" "$T/provides"; then echo "ok   provides: board ports in name order, refused ones left out"
else echo "FAIL provides"; diff "$T/provides.want" "$T/provides"; fail=1; fi

"$B/gogo" build --target sticks3 "$D/prog" -o "$T/prog.ggb" || { echo "FAIL build $D/prog"; exit 1; }
GOGO_CONFIG=$T/no-config "$VM" "$T/prog.ggb" > "$T/out" 2> "$T/err"
rc=$?
if [ $rc = 0 ] && cmp -s "$D/prog/want.out" "$T/out"; then echo "ok   program (board ports, refusal codes, posts from a thread, nested closes)"
else echo "FAIL program: exit $rc"; diff "$D/prog/want.out" "$T/out"; cat "$T/err"; fail=1; fi

# A port closed while its thread waits for room (GOGO_EFULL): the
# driver's close stops the thread before it joins it, so the VM ends.
"$B/gogo" build --target sticks3 "$D/abandon" -o "$T/abandon.ggb" || { echo "FAIL build $D/abandon"; exit 1; }
GOGO_CONFIG=$T/no-config "$VM" "$T/abandon.ggb" > "$T/abandon.out" 2> /dev/null &
pid=$!
n=0
while kill -0 $pid 2>/dev/null && [ $n -lt 100 ]; do sleep 0.1; n=$((n + 1)); done
if kill -0 $pid 2>/dev/null; then
    kill -9 $pid; echo "FAIL a ticker closed with a backlog: the VM hangs"; fail=1
elif wait $pid && grep -qx "open true" "$T/abandon.out"; then echo "ok   a ticker closed with a backlog ends"
else echo "FAIL abandon: exit status or output"; cat "$T/abandon.out"; fail=1; fi

# The board's post byte budget (ports.postbytes, here 2K): a post with
# no room left is GOGO_EFULL (-4), one larger than the whole budget
# GOGO_E2BIG (-24), and a thread that waits for room loses nothing.
"$B/gogo" build --target sticks3 "$D/burst" -o "$T/burst.ggb" || { echo "FAIL build $D/burst"; exit 1; }
printf 'ports.postbytes=2K\n' > "$T/budget-config"
printf '1000 bytes: 0 -4\n4000 bytes: -24 -24\nticker events: 2000\n' > "$T/burst.want"
GOGO_CONFIG=$T/budget-config "$VM" "$T/burst.ggb" > "$T/burst.out" 2> "$T/burst.err"
if cmp -s "$T/burst.want" "$T/burst.out"; then echo "ok   the post byte budget (ports.postbytes)"
else echo "FAIL post budget"; diff "$T/burst.want" "$T/burst.out"; cat "$T/burst.err"; fail=1; fi

# A budget under 1K is said and raised to 1K: a 1000-byte post and its
# node do not fit it.
printf 'ports.postbytes=100\n' > "$T/floor-config"
printf '1000 bytes: -24 -24\n4000 bytes: -24 -24\nticker events: 2000\n' > "$T/floor.want"
GOGO_CONFIG=$T/floor-config "$VM" "$T/burst.ggb" > "$T/floor.out" 2> "$T/floor.err"
if cmp -s "$T/floor.want" "$T/floor.out" && grep -qx 'gogo: ports.postbytes is under 1K; using 1K' "$T/floor.err"
then echo "ok   ports.postbytes has a floor of 1K"
else echo "FAIL post budget floor"; diff "$T/floor.want" "$T/floor.out"; cat "$T/floor.err"; fail=1; fi

# A board port the build should have but does not register is said at boot.
GOGO_CONFIG=$T/no-config "$VM" --expect-ports test.beta,test.missing "$T/abandon.ggb" > /dev/null 2> "$T/expect.err"
if grep -qx 'gogo: board port "test.missing" expected but not registered: is its component linked whole (WHOLE_ARCHIVE), and its GOGO_BOARD_PORT named as its gogo-driver.json says?' "$T/expect.err" &&
   ! grep -q '"test.beta" expected' "$T/expect.err"; then echo "ok   an expected board port that is missing is said at boot"
else echo "FAIL --expect-ports"; cat "$T/expect.err"; fail=1; fi

# The versions in test.newer's line come from gogo.h (dup.c makes the
# entry with GOGO_VERSION one minor up), so a version bump needs no edit.
cur=$(awk '/^#define GOGO_VERSION_(MAJOR|MINOR|PATCH) / { v = v sep $3; sep = "." } END { print v }' runtime/include/gogo.h)
newer=$(echo "$cur" | awk -F. '{ print $1 "." $2 + 1 "." $3 }')
cat > "$T/err.want" <<END
gogo: board port "gpio" not registered: a board port's name needs a vendor prefix and a '.' ("acme.sensor")
gogo: board port "test.a_name_longer_than_31_bytes" not registered: the name is too long (31 bytes at most)
gogo: board port "test.alpha" not registered: two board ports have this name (none of them is registered)
gogo: board port "test.alpha" not registered: two board ports have this name (none of them is registered)
gogo: board port "test.bad name" not registered: a bad name (letters, digits, '_', '-', '.') or entry (its size or driver)
gogo: board port "test.newer" not registered: built against gogo.h $newer, which this $cur does not run (rebuild it against this gogo.h)
END
if cmp -s "$T/err.want" "$T/err"; then echo "ok   boot lines for the refused ports"
else echo "FAIL boot lines"; diff "$T/err.want" "$T/err"; fail=1; fi

[ $fail = 0 ] && echo "test-board-ports: ok"
exit $fail
