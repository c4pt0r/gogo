# Helpers for chapter 24's `peer` scripts (sourced, not run). run.sh runs
# each script in a fresh directory with:
#   GOGO_SERVER  the gogo-server binary
#   IMAGE      the example built with gogo build (target host: wide)
# These helpers write the same files the chapter shows, with real paths.

# A shared cluster ID and key for every process of the example.
cluster=$(od -An -N16 -tx1 /dev/urandom | tr -d ' \n')
umask 077
od -An -N32 -tx1 /dev/urandom | tr -d ' \n' > cluster.psk
echo >> cluster.psk

# free_port N: print a TCP port on 127.0.0.1 that nothing listens on now;
# N (0, 1, ...) keeps the ports of one script apart.
free_port() {
    p=$(( 20000 + ($$ * 7) % 30000 + $1 * 1000 ))
    while nc -z 127.0.0.1 "$p" 2>/dev/null; do p=$((p + 1)); done
    echo "$p"
}

# peer_init NAME: make NAME's state directory and print its PeerID.
peer_init() {
    mkdir -p "$PWD/$1"
    chmod 700 "$PWD/$1"
    "$GOGO_SERVER" init-id "$PWD/$1"
}

# peer_conf NAME PORT [ID@ADDR ...]: write NAME.conf, an HMAC peer
# configuration listening on 127.0.0.1:PORT, with the given static peers.
peer_conf() {
    name=$1; port=$2; shift 2
    {
        echo "cluster=$cluster"
        echo "state-dir=$PWD/$name"
        echo "listen=127.0.0.1:$port"
        echo "advertise=127.0.0.1:$port"
        echo "security=experimental-hmac"
        echo "psk-file=$PWD/cluster.psk"
        for p in "$@"; do echo "peer=$p"; done
    } > "$name.conf"
}

# wait_for FILE TEXT: wait up to 10 s until FILE contains TEXT.
wait_for() {
    i=0
    while ! grep -qF -- "$2" "$1" 2>/dev/null; do
        i=$((i + 1))
        [ $i -gt 100 ] && { echo "timed out waiting for: $2" >&2; return 1; }
        sleep 0.1
    done
}
