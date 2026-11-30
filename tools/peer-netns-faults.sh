#!/bin/sh
# Peer fault injection in Linux network namespaces (TestPeerNetns in
# tests/dist/peer_netns_test.go). Needs passwordless sudo, iproute2, tc
# (netem), iptables and python3. Everything is created inside namespaces
# named $GOGO_NETNS_PREFIX*; the host's interfaces, routes, firewall and
# qdiscs are not modified. The trap deletes those namespaces on any exit.
#
#   tools/peer-netns-faults.sh                       all scenarios, 3 runs each
#   GOGO_NETNS_REPEAT=5 tools/peer-netns-faults.sh
#   GOGO_NETNS_ONLY=partition-both,kill9-restart tools/peer-netns-faults.sh
#   SAN=1 tools/peer-netns-faults.sh                 ASan/UBSan (LeakSanitizer) servers
set -eu
cd "$(dirname "$0")/.."
[ "$(uname -s)" = Linux ] || { echo "Linux only" >&2; exit 2; }
BUILD=${BUILD:-build}
EXTRA=
if [ "${SAN:-0}" = 1 ]; then
	BUILD=build/peer-netns-san
	EXTRA="-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -DGOGO_DEBUG=1"
fi
PREFIX=${GOGO_NETNS_PREFIX:-gf$(od -An -N2 -tx1 /dev/urandom | tr -d ' \n')}
# Lab namespaces are named ${PREFIX}t<n>-hub and ${PREFIX}t<n>-n<i>
# (tests/dist/peer_netns_test.go); only names of exactly that form are
# ever cleaned up, so a prefix cannot select unrelated namespaces.
echo "$PREFIX" | grep -Eqx '[a-z][a-z0-9]{3,5}' ||
	{ echo "GOGO_NETNS_PREFIX: 4-6 characters, a lowercase letter then [a-z0-9]" >&2; exit 2; }
make BUILD="$BUILD" EXTRA_CFLAGS="$EXTRA" peer-server peer-server-tls peer-worker-images >/dev/null
go test -c -o "$BUILD/dist-netns.test" ./tests/dist

cleanup() {
	for ns in $(ip netns list | awk '{print $1}' | grep -Ex "${PREFIX}t[0-9]+-(hub|n[0-9]+)" || true); do
		sudo ip netns pids "$ns" 2>/dev/null | xargs -r sudo kill -9 2>/dev/null || true
		sudo ip netns del "$ns" || true
	done
}
trap cleanup EXIT
trap 'exit 130' INT TERM

root=$(pwd)
sudo env GOGO_PEER_NETNS=1 GOGO_NETNS_PREFIX="$PREFIX" \
	GOGO_NETNS_REPEAT="${GOGO_NETNS_REPEAT:-3}" GOGO_NETNS_ONLY="${GOGO_NETNS_ONLY:-}" \
	GOGO_PEER_SERVER="$root/$BUILD/gogopeer" GOGO_PEER_TLS_SERVER="$root/$BUILD/gogopeer-tls" \
	GOGO_PEER_WORKER_IMAGE="$root/$BUILD/peer-worker.ggb" \
	ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 \
	"$BUILD/dist-netns.test" -test.run '^TestPeerNetns$' -test.v -test.timeout 7200s "$@"
