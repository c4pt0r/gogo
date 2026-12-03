#!/usr/bin/env python3
"""Top self-time frames per thread class from a perf.data file.

usage: perftop.py PERF.DATA [TOP]
       perftop.py --cat PERF.DATA     (shares by cost category per class)

Runs `perf report` (through sudo -n, as tools/peerbench/probe.sh records)
and folds threads into classes: gogo-io, workers (gogo-dN summed),
gogo-blocking, other. Prints, per class, its share of all samples and the
TOP symbols by share of that class (a flat, text "flame graph" of self
time; kernel symbols are marked [k]).
"""
import collections
import re
import subprocess
import sys


def cls(comm):
    if comm.startswith("gogo-d"):
        return "workers"
    if comm.startswith("gogo-io") or comm == "gogo-blocking":
        return comm
    return "other"


CATS = [
    ("TLS/HMAC crypto", r"\(libcrypto\)|\(libssl\)|aes|gcm|sha256|block$|hmac|ERR_|EVP_|ossl_|SSL_|ssl3_|tls1?_"),
    ("kernel futex wait/wake", r"futex|lll_lock|native_queued_spin_lock_slowpath"),
    ("kernel TCP/IP + netfilter", r"\[k\] .*(tcp|ip_|ipv4|inet|sock|skb|loopback|nft_|nf_|netif|napi|net_rx|backlog|dev_queue|__dev_|apparmor_socket|security_socket|sk_|csum|validate_xmit|neigh|dst_|rt_|qdisc|eth_|refill_stock|__alloc_skb|kmalloc_reserve|page_frag|consume_|memcg|mod_memcg)"),
    ("kernel epoll/poll/pipe", r"\[k\] .*(ep_|epoll|poll|pipe|eventfd|anon_pipe)"),
    ("kernel scheduler/wakeup", r"\[k\] .*(sched|dequeue|enqueue|update_curr|update_load|psi_|select_task|pick_next|switch|wake|try_to_wake|ttwu|idle|load_avg|cfs|rseq|hrtick|cpuacct|account)"),
    ("kernel syscall entry/exit + time", r"\[k\] .*(entry_SYSCALL|do_syscall|syscall_|exit_to_user|read_tsc|ktime|clock|fpregs|fpu|x64_sys|__x64|copy_|_copy|rep_movs|clear_user|fdget|fput|apparmor_file|security_file|rw_verify|vfs_|ksys_|__fsnotify|mutex_|_raw_spin|srso|retbleed|untrain|perf_)"),
    ("kernel other", r"^\[k\]"),
    ("user mutex lock/unlock", r"pthread_mutex|__pthread_mutex"),
    ("bridge scans and checks", r"^(run_io|flows_clean|terminals|credits|outgoing|announcements|local_routes|route_slot|current|ready|reserve|publish|endpoint_by_id|tx_live|flow_live|ingress|egress|diag_refresh|server_peer_bridge_drain|sync_routes|watches_drain|drains_notify|mux_frame|mux_credit|credit_send|outgoing_release)$"),
    ("peer mux/network/reactor", r"^(server_peer_mux|server_peer_network|server_reactor|reactor_|poll_once|controls|peer_|output|input|frame_|server_poller|session_|handle_|network_)"),
    ("inbox/queues/budget", r"^(server_inbox|server_message|server_budget|admissible|uncharge|charge|wake_locked|server_producer)"),
    ("malloc/free", r"malloc|free|calloc|realloc|tcache|arena|_int_"),
    ("memcpy/memset", r"mem(cpy|move|set|cmp)"),
    ("VM interpreter + codec", r"^(interp_|vm_|gogo_|actor_|heap_|msg_|codec|wide_|dist_|port_|enc_|dec_|value_|gc_|alloc_|term_|operation_|message|peer_dispatch)"),
]


def category(name):
    for cat, rx in CATS:
        if re.search(rx, name):
            return cat
    return "other user code"


def main():
    if sys.argv[1] == "--cat":
        cats_only(sys.argv[2])
        return
    path = sys.argv[1]
    top = int(sys.argv[2]) if len(sys.argv) > 2 else 12
    out = subprocess.run(["sudo", "-n", "perf", "report", "-i", path, "--no-children", "--sort", "comm,dso,sym",
                          "-F", "overhead,comm,dso,sym", "--stdio", "-g", "none", "--percent-limit", "0"],
                         capture_output=True, text=True).stdout
    by = collections.defaultdict(collections.Counter)
    total = collections.Counter()
    for line in out.splitlines():
        m = re.match(r"\s*([\d.]+)%\s+(\S+)\s+(\S+)\s+\[(.)\]\s+(.*)$", line)
        if not m:
            continue
        pct, comm, dso, kind, sym = float(m.group(1)), m.group(2), m.group(3), m.group(4), m.group(5).strip()
        c = cls(comm)
        name = ("[k] " if kind == "k" else "") + sym
        if dso.startswith("lib") and kind != "k":
            name += " (" + dso.split(".so")[0] + ")"
        by[c][name] += pct
        total[c] += pct
    for c, t in total.most_common():
        print("\n%s: %.1f%% of samples\n" % (c, t))
        print("| %% of %s | symbol |" % c)
        print("|--:|---|")
        for name, pct in by[c].most_common(top):
            print("| %.1f | %s |" % (100 * pct / t if t else 0, name.replace("|", "\\|")))


def cats_only(path):
    out = subprocess.run(["sudo", "-n", "perf", "report", "-i", path, "--no-children", "--sort", "comm,dso,sym",
                          "-F", "overhead,comm,dso,sym", "--stdio", "-g", "none", "--percent-limit", "0"],
                         capture_output=True, text=True).stdout
    by = collections.defaultdict(collections.Counter)
    total = collections.Counter()
    for line in out.splitlines():
        m = re.match(r"\s*([\d.]+)%\s+(\S+)\s+(\S+)\s+\[(.)\]\s+(.*)$", line)
        if not m:
            continue
        pct, comm, dso, kind, sym = float(m.group(1)), m.group(2), m.group(3), m.group(4), m.group(5).strip()
        name = ("[k] " if kind == "k" else "") + sym
        if dso.startswith("lib") and kind != "k":
            name += " (" + dso.split(".so")[0] + ")"
        c = cls(comm)
        by[c][category(name)] += pct
        total[c] += pct
    for c, t in total.most_common():
        if t < 1:
            continue
        print("\n%s: %.1f%% of samples\n" % (c, t))
        print("| %% of %s | category |" % c)
        print("|--:|---|")
        for name, pct in by[c].most_common():
            print("| %.1f | %s |" % (100 * pct / t if t else 0, name))


if __name__ == "__main__":
    main()
