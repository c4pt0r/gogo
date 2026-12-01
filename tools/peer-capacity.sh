#!/usr/bin/env bash
# Idle-Actor capacity of gogo-server (peer mode) on one Linux host
# (docs/plans/2026-11-30-peer-box1.md). Starts PROCS gogo-server processes with
# DOMAINS domains each; every domain runs the benchmark fixture's hold role
# (runtime/server/bench/peer: ACTORS idle Actors blocked in Receive). Waits
# until every domain reported, samples memory and kernel resources, stops
# all processes with SIGTERM and prints one JSON line.
#
#   tools/peer-capacity.sh PROCS DOMAINS ACTORS [BUILD]
#
# BUILD (default build) must hold gogo-server and peer-bench.ggb
# (make peer-bench). Environment: CAP_MAX_ACTORS (--max-actors, default
# ACTORS + 2), CAP_MEMORY_MB (--memory-mb, default 64), CAP_MIN_AVAIL_GB
# (refuse to start another process below this MemAvailable, default 30),
# CAP_TIMEOUT (seconds to wait for the spawns, default 1800), CAP_DIR
# (work directory, default a new /tmp/gogo-cap-*). Processes start in
# batches of CAP_BATCH (default 8). The run aborts and stops everything if
# swap use grows by more than 64 MiB.
set -euo pipefail
umask 077

procs=${1:?PROCS}
domains=${2:?DOMAINS}
actors=${3:?ACTORS}
build=${4:-build}
max_actors=${CAP_MAX_ACTORS:-$((actors + 2))}
memory_mb=${CAP_MEMORY_MB:-64}
min_avail_gb=${CAP_MIN_AVAIL_GB:-30}
timeout=${CAP_TIMEOUT:-1800}
batch=${CAP_BATCH:-8}
bin=$(cd "$build" && pwd)/gogo-server
image=$(cd "$build" && pwd)/peer-bench.ggb
dir=${CAP_DIR:-$(mktemp -d /tmp/gogo-cap-XXXXXX)}
mkdir -p "$dir"
chmod 700 "$dir"

meminfo() { awk -v k="$1:" '$1 == k { print $2 }' /proc/meminfo; }
swap_used() { echo $(($(meminfo SwapTotal) - $(meminfo SwapFree))); }
now_ms() { date +%s%3N; }
holds() { cat "$dir"/p*.log 2>/dev/null | grep -c BENCH-HOLD || true; }

pids=()
stop_all() {
	for p in "${pids[@]}"; do kill -TERM "$p" 2>/dev/null || true; done
	for p in "${pids[@]}"; do
		while kill -0 "$p" 2>/dev/null; do sleep 0.05; done
	done
}
abort() {
	echo "peer-capacity: $*" >&2
	stop_all
	[[ -n ${CAP_DIR:-} ]] || rm -rf "$dir"
	exit 1
}
trap 'stop_all' INT TERM

swap0=$(swap_used)
avail0=$(meminfo MemAvailable)
printf '%s\n' "$(printf '71%.0s' $(seq 32))" > "$dir/psk"
chmod 600 "$dir/psk"
start_ms=$(now_ms)
for ((i = 0; i < procs; i++)); do
	if ((i % batch == 0 && i > 0)); then
		# Let the previous batch finish spawning before checking headroom.
		while (($(holds) < i * domains)); do
			(($(swap_used) - swap0 > 65536)) && abort "swap in use"
			sleep 0.2
		done
		avail=$(meminfo MemAvailable)
		((avail / 1048576 < min_avail_gb)) && abort "MemAvailable $((avail / 1048576)) GiB below $min_avail_gb GiB at process $i"
	fi
	p=$dir/p$i
	mkdir -p "$p/state"
	chmod 700 "$p" "$p/state"
	printf 'gogo-peer-id-v1\n%032x\n' $((i + 1)) > "$p/state/peer.id"
	cat > "$p.conf" <<EOF
cluster=cacacacacacacacacacacacacacacaca
state-dir=$p/state
listen=127.0.0.1:$((40000 + i))
advertise=127.0.0.1:$((40000 + i))
security=experimental-hmac
psk-file=$dir/psk
EOF
	chmod 600 "$p.conf"
	args=(--peer-config "$p.conf" --max-actors "$max_actors" --memory-mb "$memory_mb")
	for ((d = 1; d <= domains; d++)); do
		args+=(--domain "$d:$image" --set "$d:bench.role=hold" --set "$d:bench.actors=$actors")
	done
	"$bin" "${args[@]}" > "$p.log" 2> "$p.err" &
	pids+=($!)
done
deadline=$((SECONDS + timeout))
while (($(holds) < procs * domains)); do
	(($(swap_used) - swap0 > 65536)) && abort "swap in use"
	((SECONDS > deadline)) && abort "timeout"
	for p in "${pids[@]}"; do kill -0 "$p" 2>/dev/null || abort "process $p exited: $(cat "$dir"/p*.err | tail -5)"; done
	sleep 0.1
done
ready_ms=$(now_ms)
sleep 2 # settle, then sample
rss=0 threads=0 fds=0 maps=0
for p in "${pids[@]}"; do
	rss=$((rss + $(awk '$1 == "VmRSS:" { print $2 }' "/proc/$p/status")))
	threads=$((threads + $(awk '$1 == "Threads:" { print $2 }' "/proc/$p/status")))
	fds=$((fds + $(find "/proc/$p/fd" -mindepth 1 | wc -l)))
	maps=$((maps + $(wc -l < "/proc/$p/maps")))
done
avail1=$(meminfo MemAvailable)
swap1=$(swap_used)
spawn_us=$(cat "$dir"/p*.log | sed -n 's/.*BENCH-HOLD actors=[0-9]* us=\([0-9]*\).*/\1/p' | sort -n | awk '{ a[NR] = $1; s += $1 } END { printf "%d %d %d", a[1], a[int((NR + 1) / 2)], a[NR] }')
read -r spawn_min spawn_med spawn_max <<< "$spawn_us"
stop0=$(now_ms)
stop_all
stop_ms=$(($(now_ms) - stop0))
total=$((procs * domains * actors))
errors=$(cat "$dir"/p*.err | grep -c -E 'crashed|failed|error=[1-9]' || true)
# VM heap peaks from the final domain lines (bytes, summed over domains).
mem_peak=$(cat "$dir"/p*.err | sed -n 's/^server domain=.* mem_peak=\([0-9]*\).*/\1/p' | awk '{ s += $1 } END { printf "%d", s }')
printf '{"type":"capacity","utc":"%s","procs":%d,"domains":%d,"actors_per_domain":%d,"max_actors":%d,"memory_mb":%d,"total_actors":%d,"rss_kib":%d,"threads":%d,"fds":%d,"maps":%d,"mem_available_drop_kib":%d,"swap_delta_kib":%d,"wall_ready_ms":%d,"domain_spawn_us_min":%d,"domain_spawn_us_median":%d,"domain_spawn_us_max":%d,"stop_ms":%d,"vm_mem_peak_bytes":%d,"stderr_error_lines":%d}\n' \
	"$(date -u +%FT%TZ)" "$procs" "$domains" "$actors" "$max_actors" "$memory_mb" "$total" "$rss" "$threads" "$fds" "$maps" \
	$((avail0 - avail1)) $((swap1 - swap0)) $((ready_ms - start_ms)) "$spawn_min" "$spawn_med" "$spawn_max" "$stop_ms" "$mem_peak" "$errors"
[[ -n ${CAP_DIR:-} ]] || rm -rf "$dir"
