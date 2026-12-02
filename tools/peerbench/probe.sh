#!/bin/sh
# Linux probes for peerbench -probe (docs/plans/2026-12-02-server-scaling-measurements.md).
#
#   go run ./tools/peerbench ... -probe 'tools/peerbench/probe.sh MODE {pid} {sec} build/probes/{case}-r{rep}-{name}'
#
# MODE:
#   stat      perf stat --per-thread: task-clock, context switches, migrations,
#             cycles, instructions, cache and L1d misses, syscalls
#   trace     perf trace -s: per-thread syscall counts and times
#   record    perf record (no call graph) -> BASE.data; prints per-thread
#             top symbols (self time)
#   graph     perf record --call-graph dwarf -> BASE.data; prints callers of
#             the hottest symbols per thread
#   lock      bpftrace: time blocked in futex waits per thread and futex address
#             (perf lock contention -b needs a BPF-enabled perf build)
#   offcpu    offcputime-bpfcc -f: off-CPU stacks per thread (folded)
#   mutex     mutexprof reset/dump: build with `make mutexprof`, start the processes with
#             -env 'LD_PRELOAD=$PWD/build/mutexprof.so;MUTEXPROF_DIR=$PWD/build/mp/{case}-{name}'
#             and pass that directory as BASE; summarize with mutexprof/report.py
#
# perf runs through `sudo -n` (perf_event_paranoid is not changed). Probes
# add overhead: use them for shares and per-message counts, and take
# throughput from unprobed runs.
set -u
mode=$1 pid=$2 sec=$3 base=${4:-/tmp/peerbench-probe}
perf="sudo -n perf"
case $mode in
stat)
	$perf stat --per-thread -p "$pid" -x, \
		-e task-clock,context-switches,cpu-migrations,cycles,instructions,cache-misses,L1-dcache-load-misses,raw_syscalls:sys_enter \
		-- sleep "$sec" 2>&1
	;;
trace)
	$perf trace -s -p "$pid" -- sleep "$sec" 2>&1 | grep -v '^$'
	;;
record)
	$perf record -q -F 2999 -p "$pid" -o "$base.data" -- sleep "$sec" >/dev/null 2>&1
	$perf report -i "$base.data" --no-children --sort comm,dso,sym --percent-limit 0.7 --stdio 2>/dev/null | grep -v '^#' | grep -v '^$'
	;;
graph)
	$perf record -q -F 999 --call-graph dwarf,16384 -p "$pid" -o "$base.data" -- sleep "$sec" >/dev/null 2>&1
	$perf report -i "$base.data" --no-children --sort comm,sym --percent-limit 2 -G --stdio 2>/dev/null | grep -v '^$' | head -400
	;;
lock)
	sudo -n timeout "$sec" bpftrace -q -e '
tracepoint:syscalls:sys_enter_futex /pid == '"$pid"' && (args->op & 127) == 0 || pid == '"$pid"' && (args->op & 127) == 9/ {
	@start[tid] = nsecs; @addr[tid] = args->uaddr; }
tracepoint:syscalls:sys_exit_futex /@start[tid]/ {
	@wait_us[comm, @addr[tid]] = sum((nsecs - @start[tid]) / 1000); @waits[comm, @addr[tid]] = count();
	delete(@start[tid]); delete(@addr[tid]); }
END { clear(@start); clear(@addr); }' 2>&1
	;;
offcpu)
	sudo -n offcputime-bpfcc -f -p "$pid" "${sec%.*}" 2>/dev/null
	;;
mutex)
	touch "$base/reset"
	sleep "$sec"
	touch "$base/dump"
	sleep 0.2
	ls "$base"/mutexprof-*[0-9].txt
	;;
*)
	echo "unknown mode $mode" >&2
	exit 2
	;;
esac
