#!/bin/sh
# gogo-server's mutual TLS smoke test (the release workflow runs it on
# every gogo-server it can run): two processes on 127.0.0.1, each with a
# certificate from a throwaway CA, the client domain Calls the store in
# the other process (book chapter 24's counter, docs/book/examples/24-counter).
#
#   tools/server-smoke.sh GOGO GOGO_SERVER [RUN...]
#
# GOGO builds the program; GOGO_SERVER is the server to test, run as
# RUN... GOGO_SERVER (e.g. "qemu-aarch64-static") when RUN is given.
# Needs OpenSSL 3's command line ($OPENSSL, default openssl; not the
# LibreSSL openssl of macOS). Exit 0 when the client saw its three Calls
# answered and both processes ended cleanly.
set -eu
[ $# -ge 2 ] || { echo "usage: tools/server-smoke.sh GOGO GOGO_SERVER [RUN...]" >&2; exit 2; }
gogo=$1 server=$2
shift 2
cd "$(dirname "$0")/.."
repo=$(pwd)
openssl=${OPENSSL:-openssl}
"$openssl" version | grep -q '^OpenSSL 3' || { echo "server-smoke: needs OpenSSL 3 ($openssl: $("$openssl" version))" >&2; exit 2; }
work=$(mktemp -d)
pid=""
cleanup() { [ -n "$pid" ] && kill "$pid" 2>/dev/null; rm -rf "$work"; }
# finish PID SECONDS: wait for PID, killing it after SECONDS; its status,
# or 124 when it had to be killed.
finish() {
    ( sleep "$2"; touch "$work/killed-$1"; kill "$1" 2>/dev/null ) &
    dog=$!
    wait "$1"; rc=$?
    kill "$dog" 2>/dev/null; wait "$dog" 2>/dev/null
    if [ -e "$work/killed-$1" ]; then return 124; fi
    return "$rc"
}
# free_port: a TCP port of 127.0.0.1 nothing listens on now (random, so two
# runs at once rarely collide; the run is retried when one is taken anyway).
free_port() {
    while :; do
        p=$((20000 + $(od -An -N2 -tu2 /dev/urandom | tr -d ' ') % 40000))
        if command -v nc >/dev/null 2>&1 && nc -z 127.0.0.1 "$p" 2>/dev/null; then continue; fi
        echo "$p"; return
    done
}
trap cleanup EXIT
work=$(cd "$work" && pwd -P)

"$gogo" build "$repo/docs/book/examples/24-counter" -o "$work/counter.ggb"
cluster=$(od -An -N16 -tx1 /dev/urandom | tr -d ' \n')
umask 077
"$openssl" req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -noenc \
    -keyout "$work/ca.key" -out "$work/ca.pem" -days 2 -subj /CN=smoke-ca 2>/dev/null
for n in a b; do
    mkdir "$work/state-$n"
    id=$("$@" "$server" init-id "$work/state-$n")
    eval "id_$n=$id"
    "$openssl" req -new -newkey ec -pkeyopt ec_paramgen_curve:P-256 -noenc \
        -keyout "$work/$n.key" -out "$work/$n.csr" -subj "/CN=peer-$n" \
        -addext "subjectAltName=URI:urn:gogo:peer:$cluster:$id" \
        -addext "extendedKeyUsage=serverAuth,clientAuth" 2>/dev/null
    "$openssl" x509 -req -in "$work/$n.csr" -CA "$work/ca.pem" -CAkey "$work/ca.key" -days 2 \
        -copy_extensions copy -out "$work/$n.pem" 2>/dev/null
done
conf() { # NAME PORT PEER_ID PEER_PORT
    printf 'cluster=%s\nstate-dir=%s\nlisten=127.0.0.1:%s\nadvertise=127.0.0.1:%s\nsecurity=mutual-tls\n' \
        "$cluster" "$work/state-$1" "$2" "$2"
    printf 'tls-cert-file=%s\ntls-key-file=%s\ntls-ca-file=%s\npeer=%s@127.0.0.1:%s\n' \
        "$work/$1.pem" "$work/$1.key" "$work/ca.pem" "$3" "$4"
}
# pair: one run of the store (a) and the client (b) on fresh ports; 0 when
# both ended cleanly within 30 s.
pair() {
    port_a=$(free_port); port_b=$(free_port)
    # shellcheck disable=SC2154 # id_a and id_b are set by eval above
    { conf a "$port_a" "$id_b" "$port_b" > "$work/a.conf"; conf b "$port_b" "$id_a" "$port_a" > "$work/b.conf"; }
    "$@" "$server" --peer-config "$work/a.conf" --domain "1:$work/counter.ggb" >"$work/a.out" 2>"$work/a.err" &
    pid=$!
    "$@" "$server" --peer-config "$work/b.conf" --domain "2:$work/counter.ggb" \
        --set 2:role=client --set "2:target.peer=$id_a" >"$work/b.out" 2>"$work/b.err" &
    client=$!
    finish "$client" 30 || { echo "server-smoke: client failed ($?)"; cat "$work/b.out" "$work/b.err" "$work/a.err"; return 1; }
    finish "$pid" 30 || { echo "server-smoke: store failed ($?)"; cat "$work/a.out" "$work/a.err"; return 1; }
    pid=""
}
ok=""
for attempt in 1 2 3; do
    if pair "$@"; then ok=1; break; fi
    [ -n "$pid" ] && kill "$pid" 2>/dev/null && wait "$pid" 2>/dev/null; pid=""
    # Only a port taken meanwhile is worth another try.
    grep -q "runtime setup failed" "$work/a.err" "$work/b.err" 2>/dev/null || exit 1
    echo "server-smoke: a port was taken, retrying ($attempt)"
done
[ -n "$ok" ] || exit 1
for want in "[domain 2/1] added 1 total 1" "[domain 2/1] added 3 total 6"; do
    grep -qF "$want" "$work/b.out" || { echo "server-smoke: client lacks: $want"; cat "$work/b.out" "$work/b.err"; exit 1; }
done
grep -qF "[domain 1/1] store stopped, total 6" "$work/a.out" || { echo "server-smoke: store lacks its stop"; cat "$work/a.out"; exit 1; }
echo "server-smoke: mutual TLS Call between two processes ok"
