#!/usr/bin/env python3
"""Per-thread-class costs per completed operation from peerbench JSONL.

usage: statsum.py FILE.jsonl...

For every result record prints, per process and thread class (io =
gogo-io, workers = gogo-dN summed, blocking, main), the CPU used (cores),
context switches per op (from /proc, always recorded), and, when the case
ran with `-probe 'tools/peerbench/probe.sh stat ...'`, cycles, instructions,
syscalls and cache misses per op from the perf stat CSV. "op" is one
completed message (Calls, or Sends + sync Calls in mode send).
"""
import collections
import json
import os
import re
import sys


def cls(name):
    name = re.sub(r"-\d+$", "", name)
    if name.startswith("gogo-d"):
        return "workers"
    if name.startswith("gogo-io"):
        return "io"
    if name == "gogo-blocking":
        return "blocking"
    return "main"


def perf_stat(path):
    out = collections.defaultdict(lambda: collections.defaultdict(float))
    if not path or not os.path.exists(path):
        return None
    for line in open(path):
        f = line.strip().split(",")
        if len(f) < 4 or f[1].startswith("<"):
            continue
        try:
            v = float(f[1])
        except ValueError:
            continue
        out[cls(f[0])][f[3]] += v
    return out


def main():
    print("| case | proc | thread | cores | ctxsw/op | syscalls/op | kcycles/op | IPC | cache-miss/op | L1d-miss/op |")
    print("|---|---|---|--:|--:|--:|--:|--:|--:|--:|")
    for path in sys.argv[1:]:
        for line in open(path):
            try:
                rec = json.loads(line)
            except ValueError:
                continue
            if rec.get("type") != "result":
                continue
            c = rec["case"]
            secs = c["ms"] / 1000.0
            ops = rec["completed_per_second"] * secs
            if not ops:
                continue
            for p in rec["processes"]:
                cpu = collections.defaultdict(float)
                for k, v in (p.get("thread_cpu_s") or {}).items():
                    cpu[cls(k)] += v
                sw = collections.defaultdict(float)
                for k, v in (p.get("thread_ctxsw") or {}).items():
                    sw[cls(k)] += v
                st = perf_stat(p.get("probe"))
                for k in ("io", "workers", "main"):
                    if cpu.get(k, 0) < 0.005 * secs and k == "main":
                        continue
                    row = [c["name"], p["name"], k, "%.2f" % (cpu.get(k, 0) / secs), "%.2f" % (sw.get(k, 0) / ops)]
                    if st and k in st:
                        s = st[k]
                        cyc = s.get("cycles", 0)
                        row += ["%.2f" % (s.get("raw_syscalls:sys_enter", 0) / ops), "%.1f" % (cyc / ops / 1e3),
                                "%.2f" % (s.get("instructions", 0) / cyc if cyc else 0),
                                "%.1f" % (s.get("cache-misses", 0) / ops), "%.1f" % (s.get("L1-dcache-load-misses", 0) / ops)]
                    else:
                        row += ["-"] * 5
                    print("| " + " | ".join(row) + " |")


if __name__ == "__main__":
    main()
