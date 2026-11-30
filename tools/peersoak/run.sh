#!/bin/sh
# Build and start a detached peer soak (tools/peersoak).
#
#   tools/peersoak/run.sh [peersoak flags...]        e.g. -duration 24h
#
# Environment:
#   SOAK_SAN=1        build gogopeer-tls with -fsanitize=address,undefined
#   SOAK_CPUS=0-7     CPU list for taskset (Linux); all processes inherit it
#   SOAK_OUT=dir      output directory (default /tmp/gogo-soak-<time>)
#   SOAK_FOREGROUND=1 run in the foreground instead of setsid/nohup
#
# The driver writes driver.log, timeline.jsonl, summary.{txt,json} and
# nodes/*.log under the output directory, and exits 1 on any violation
# (the exit status is also written to exit-status).
set -eu
cd "$(dirname "$0")/../.."
if [ "${SOAK_SAN:-0}" = 1 ]; then
	build=build/peer-soak-san
	make -s peer-soak-san >/dev/null
	san=-san
else
	build=build
	make -s peer-soak >/dev/null
	san=
fi
out=${SOAK_OUT:-/tmp/gogo-soak-$(date +%Y%m%d-%H%M%S)}
mkdir -p "$out"
# Copy the binaries so a rebuild of the tree cannot change a running soak.
cp "$build/gogopeer-tls" "$build/peersoak.ggb" "$build/peersoak" "$out/"
git rev-parse HEAD >"$out/revision" 2>/dev/null || true
pin=
if command -v taskset >/dev/null 2>&1; then
	pin="taskset -c ${SOAK_CPUS:-0-7}"
fi
set -- $pin nice -n 5 "$out/peersoak" -bin "$out/gogopeer-tls" -image "$out/peersoak.ggb" -out "$out" $san "$@"
if [ "${SOAK_FOREGROUND:-0}" = 1 ]; then
	status=0
	"$@" 2>&1 | tee "$out/driver.log" || status=$?
	exit $status
fi
setsid nohup sh -c '"$@" >"$0/driver.log" 2>&1 </dev/null; echo $? >"$0/exit-status"' "$out" "$@" &
echo "peersoak started: pid $! out $out"
echo "follow: tail -f $out/driver.log; result: $out/summary.txt and $out/exit-status"
