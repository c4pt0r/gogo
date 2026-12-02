#!/usr/bin/env python3
"""Summarize a mutexprof dump (tools/peerbench/mutexprof/mutexprof.c).

usage: report.py BINARY DUMP [WINDOW_SECONDS [MESSAGES]]

Symbolizes calling sites with addr2line against BINARY (the gogo-server
that was profiled) and prints three tables: per mutex (labelled by the
source file that locks it most), per thread class and mutex, and the top
calling sites. With WINDOW_SECONDS, times are also shown as a share of one
thread-second; with MESSAGES, acquisitions per message.
"""
import collections
import os
import re
import subprocess
import sys


def thread_class(comm):
    if comm.startswith("gogo-d"):
        return "worker"
    if comm in ("gogo-io", "gogo-blocking"):
        return comm
    return "other"


def symbolize(binary, offsets):
    if not offsets:
        return {}
    out = subprocess.run(["addr2line", "-f", "-s", "-e", binary] + offsets,
                         capture_output=True, text=True, check=False).stdout.split("\n")
    res = {}
    for i, off in enumerate(offsets):
        fn = out[2 * i] if 2 * i < len(out) else "?"
        loc = out[2 * i + 1] if 2 * i + 1 < len(out) else "?"
        res[off] = (fn, re.sub(r" \(discriminator \d+\)", "", loc))
    return res


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        sys.exit(2)
    binary, path = sys.argv[1], sys.argv[2]
    window = float(sys.argv[3]) if len(sys.argv) > 3 else 0
    msgs = float(sys.argv[4]) if len(sys.argv) > 4 else 0
    rows = []
    for line in open(path):
        if line.startswith("#"):
            continue
        f = line.split()
        if len(f) != 10:
            continue
        tid, comm, mutex, mod, off = f[:5]
        acq, cont, wait, maxw, hold = map(int, f[5:])
        rows.append(dict(comm=comm, cls=thread_class(comm), mutex=mutex, mod=mod, off=off,
                         acq=acq, cont=cont, wait=wait, maxw=maxw, hold=hold))
    base = os.path.basename(binary)
    offs = sorted({r["off"] for r in rows if os.path.basename(r["mod"]) == base})
    syms = symbolize(binary, offs)
    for r in rows:
        if os.path.basename(r["mod"]) == base:
            fn, loc = syms.get(r["off"], ("?", "?"))
        else:
            fn, loc = os.path.basename(r["mod"]), "?"
        r["fn"], r["file"] = fn, loc.split(":")[0]
        r["site"] = fn + " " + loc

    # Label each mutex by the file that acquires it most.
    files = collections.defaultdict(collections.Counter)
    for r in rows:
        files[r["mutex"]][r["file"]] += r["acq"]
    label = {m: c.most_common(1)[0][0] for m, c in files.items()}

    def agg(keyf):
        d = collections.defaultdict(lambda: dict(acq=0, cont=0, wait=0, maxw=0, hold=0))
        for r in rows:
            a = d[keyf(r)]
            a["acq"] += r["acq"]; a["cont"] += r["cont"]; a["wait"] += r["wait"]; a["hold"] += r["hold"]
            a["maxw"] = max(a["maxw"], r["maxw"])
        return d

    def fmt_row(name, a):
        cols = [name, "%d" % a["acq"], "%.1f%%" % (100.0 * a["cont"] / a["acq"] if a["acq"] else 0),
                "%.1f" % (a["wait"] / 1e6), "%.0f" % (a["maxw"] / 1e3), "%.1f" % (a["hold"] / 1e6),
                "%.0f" % (a["hold"] / a["acq"] if a["acq"] else 0)]
        if window:
            cols.append("%.1f%%" % (100.0 * a["wait"] / 1e9 / window))
            cols.append("%.1f%%" % (100.0 * a["hold"] / 1e9 / window))
        if msgs:
            cols.append("%.2f" % (a["acq"] / msgs))
        return "| " + " | ".join(cols) + " |"

    head = ["acquired", "contended", "wait ms", "max wait us", "held ms", "ns/hold"]
    if window:
        head += ["wait/thread-s", "held/s"]
    if msgs:
        head += ["acq/msg"]

    def table(title, d, limit=None, keyname="mutex"):
        print("\n" + title + "\n")
        print("| " + keyname + " | " + " | ".join(head) + " |")
        print("|---|" + "--:|" * len(head))
        items = sorted(d.items(), key=lambda kv: -(kv[1]["wait"] + kv[1]["hold"]))
        for k, a in items[:limit]:
            print(fmt_row(k if isinstance(k, str) else " / ".join(k), a))

    table("Per mutex (label: file with most acquisitions)", agg(lambda r: "%s %s" % (label[r["mutex"]], r["mutex"])), 12)
    table("Per thread class and mutex", agg(lambda r: (r["cls"], "%s %s" % (label[r["mutex"]], r["mutex"]))), 20, "thread / mutex")
    table("Top calling sites by wait + hold", agg(lambda r: (r["cls"], r["site"])), 25, "thread / site")


if __name__ == "__main__":
    main()
