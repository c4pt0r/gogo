#!/bin/sh
# make test-gpio-sim: runs TEST (platform/linux/test/test_gpio_sim.c)
# against the kernel's gpio-sim, as root:
#
#   sudo tools/gpio-sim.sh build/test_gpio_sim
#
# Loads gpio-sim, makes a 54-line chip labelled "gogo-gpio-sim" through
# configfs, runs TEST with the chip's sysfs directory in $GOGO_GPIO_SIM,
# and removes the chip. Without the module (or configfs), it says
# "skipped" and exits 0, so CI on a runner without it does not fail.
set -u
[ $# -eq 1 ] || { echo "usage: tools/gpio-sim.sh TEST" >&2; exit 2; }
test=$1
skip() { echo "test-gpio-sim: skipped ($1)"; exit 0; }
[ "$(id -u)" = 0 ] || skip "not root"
modprobe gpio-sim 2>/dev/null || skip "no gpio-sim module"
cfg=/sys/kernel/config/gpio-sim
[ -d "$cfg" ] || mount -t configfs none /sys/kernel/config 2>/dev/null
[ -d "$cfg" ] || skip "no configfs gpio-sim directory"
d=$cfg/gogo-test-$$
mkdir "$d" "$d/bank0" || skip "cannot make a simulated chip"
cleanup() {
    echo 0 > "$d/live" 2>/dev/null
    rmdir "$d/bank0" "$d" 2>/dev/null
}
trap cleanup EXIT
if ! { echo 54 > "$d/bank0/num_lines" && echo gogo-gpio-sim > "$d/bank0/label" && echo 1 > "$d/live"; }; then
    skip "cannot bring the simulated chip up"
fi
dev=$(cat "$d/dev_name") chip=$(cat "$d/bank0/chip_name")
sys=/sys/devices/platform/$dev/$chip
[ -d "$sys/sim_gpio0" ] || { echo "test-gpio-sim: no $sys/sim_gpio0" >&2; exit 1; }
echo "test-gpio-sim: /dev/$chip ($sys)"
GOGO_GPIO_SIM=$sys "$test"
