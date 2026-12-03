#!/bin/sh
# shellcheck disable=SC2016,SC2029,SC2015 # $HOME and $srv expand on the Pi, on purpose; ok and bad never fail
# The Raspberry Pi board acceptance (docs/plans/2026-12-02-rpi-board-design.md
# section 16), against a Pi with a Whisplay HAT over ssh:
#
#   tools/rpi-acceptance.sh [-i] [HOST]      (HOST default pi5-whisplay)
#
# Needs: this tree's gogo (make gogo-cmd: build/gogo); gogo-server for the
# Pi in ~/.local/bin/gogo-server there (a linux/arm64 build: make server
# on the Pi, or the release's gogo-server-linux-arm64); nothing else
# holding the HAT's lines (sudo systemctl stop whisplay-status, if that
# service runs). The checks only read the Pi's pins (pinctrl get), except
# one: the edge check moves the pull of BCM 26, a free line on a plain
# Whisplay HAT (the Joy variant's centre key), with pinctrl set, and puts
# it back to its default pull-down.
#
# Automatic checks (no one at the Pi):
#   1. the LED through gpio.LedRed/Green/Blue: each colour read back on
#      the wire while it is set (active low: on is lo);
#   2. refusals: the backlight's line Busy (reserved), ButtonB NotFound,
#      pin 17 Busy while ButtonA holds it, a line another program holds
#      Busy with its holder named;
#   3. edges of a real line through the kernel (BCM 26 moved by its pull),
#      with a 5-toggle burst inside the 20 ms debounce, idle and with a
#      busy domain (the pump): each burst gives one delivery;
#   4. after every run: the backlight and LED lines are inputs pulled up
#      (dark), and no gogo-server is left.
# With -i, then the steps a person checks at the Pi (gogo run, Ctrl-C to
# end each): the console program (button presses, LED colours) and the
# Whisplay demo (screen, button, LED).
set -u
inter=0
[ "${1:-}" = "-i" ] && { inter=1; shift; }
host=${1:-pi5-whisplay}
cd "$(dirname "$0")/.." || exit 2
gogo=build/gogo
[ -x "$gogo" ] || { echo "rpi-acceptance: build gogo first (make gogo-cmd)" >&2; exit 2; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
fail=0
ok() { echo "ok   $*"; }
bad() { echo "FAIL $*"; fail=1; }
srv='$HOME/.local/bin/gogo-server'

for p in leds edges console; do
    "$gogo" build --target rpi-whisplay -o "$tmp/$p.ggb" "tools/rpi-acceptance/$p" || exit 2
done
"$gogo" build --target rpi-whisplay -o "$tmp/whisplay.ggb" examples/whisplay || exit 2
scp -q "$tmp"/*.ggb "$host:/tmp/" || exit 2
ssh "$host" "test -x $srv" || { echo "rpi-acceptance: no ~/.local/bin/gogo-server on $host" >&2; exit 2; }
ssh "$host" 'systemctl is-active --quiet whisplay-status' && {
    echo "rpi-acceptance: whisplay-status holds the HAT's lines: sudo systemctl stop whisplay-status" >&2; exit 2; }

dark() {   # dark WHAT: the backlight and LED lines pulled up, no server left
    out=$(ssh "$host" 'pinctrl get 22-25; pgrep -x gogo-server || true')
    if [ "$(echo "$out" | grep -c 'ip    pu | hi')" = 4 ] && ! echo "$out" | grep -qv '^2[2-5]:'; then
        ok "$1: dark after exit (22-25 inputs pulled up)"
    else bad "$1: not dark after exit:"; echo "$out"; fi
}

# 1. LED colours
ssh "$host" "$srv --board rpi-whisplay --fs-root /tmp/gogo-acc /tmp/leds.ggb > /tmp/acc-leds.out 2>&1 &
sleep 1.4; for i in 1 2 3 4 5; do pinctrl get 23-25 | tr '\n' ' '; echo; sleep 1; done; sleep 0.5" > "$tmp/leds"
want="25:lo 24:hi 23:hi|25:hi 24:lo 23:hi|25:hi 24:hi 23:lo|25:lo 24:lo 23:lo|25:hi 24:hi 23:hi"
i=0
for colour in red green blue white off; do
    i=$((i + 1))
    line=$(sed -n "${i}p" "$tmp/leds")
    exp=$(echo "$want" | cut -d'|' -f"$i")
    good=1
    for pv in $exp; do
        pin=${pv%%:*} lv=${pv##*:}
        echo "$line" | grep -q "$pin: op d. p. | $lv" || good=0
    done
    if [ $good = 1 ]; then ok "LED $colour on the wire ($exp)"; else bad "LED $colour: $line (want $exp)"; fi
done
dark "leds"

# 2. refusals
ssh "$host" "gpiomon -c gpiochip0 -C acc-holder 26 >/dev/null 2>&1 & m=\$!; sleep 0.3
$srv --board rpi-whisplay --fs-root /tmp/gogo-acc /tmp/edges.ggb 26 idle 1 2>&1; kill \$m
timeout -s INT 2 $srv --board rpi-whisplay --fs-root /tmp/gogo-acc /tmp/console.ggb 2>&1; true" > "$tmp/ref"
grep -q 'gpio: line 26 is held by "acc-holder"' "$tmp/ref" && grep -q 'line 26 not open: busy' "$tmp/ref" &&
    ok "a line another program holds: Busy, holder named" || { bad "held line"; cat "$tmp/ref"; }
grep -q 'pin 22 (backlight): Busy' "$tmp/ref" && ok "pin 22 (reserved: backlight) Busy" || bad "pin 22"
grep -q 'ButtonB: NotFound' "$tmp/ref" && ok "ButtonB NotFound (the Whisplay has one button)" || bad "ButtonB"
grep -q 'pin 17 while ButtonA is open: Busy' "$tmp/ref" && ok "pin 17 Busy while ButtonA holds it" || bad "pin 17"
dark "refusals"

# 3. edges, idle and busy: pu, pd, a 5-toggle burst ending high, pd
for mode in idle busy; do
    ssh "$host" "pinctrl set 26 pd; $srv --board rpi-whisplay --fs-root /tmp/gogo-acc /tmp/edges.ggb 26 $mode 4 > /tmp/acc-e.out 2>&1 &
sleep 1; pinctrl set 26 pu; sleep 0.5; pinctrl set 26 pd; sleep 0.5
pinctrl set 26 pu; pinctrl set 26 pd; pinctrl set 26 pu; pinctrl set 26 pd; pinctrl set 26 pu
sleep 0.5; pinctrl set 26 pd; sleep 3; pinctrl set 26 pd; cat /tmp/acc-e.out" > "$tmp/e-$mode"
    vals=$(grep 'edges: at' "$tmp/e-$mode" | awk '{print $NF}' | tr '\n' ' ')
    if [ "$vals" = "1 0 1 0 " ] && grep -q 'edges: total 4' "$tmp/e-$mode"; then
        ok "edges ($mode): 1 0 1 0, the burst one delivery"
    else bad "edges ($mode): $vals"; cat "$tmp/e-$mode"; fi
done
dark "edges"

if [ $inter = 1 ]; then
    cat > "$tmp/gogo.toml" <<EOF
target = "rpi-whisplay"
port = "ssh://$host"
EOF
    mkdir -p "$tmp/console" "$tmp/demo"
    cp tools/rpi-acceptance/console/main.gg "$tmp/console/"; cp "$tmp/gogo.toml" "$tmp/console/"
    cp examples/whisplay/main.gg "$tmp/demo/"; cp "$tmp/gogo.toml" "$tmp/demo/"
    echo "== at the Pi: short presses step the LED (red, green, blue, white, off), a long one"
    echo "   (0.6 s) toggles busy mode, a very long one (1.5 s) ends; the console shows each"
    echo "   edge and key on the LCD too"
    "$gogo" run "$tmp/console"; dark "console"
    echo "== the Whisplay demo: the screen, the one button, the LED; a very long press ends"
    "$gogo" run "$tmp/demo"; dark "demo"
fi
[ $fail = 0 ] && echo "rpi-acceptance: all checks passed" || echo "rpi-acceptance: FAILED"
exit $fail
