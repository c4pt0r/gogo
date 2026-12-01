#!/bin/sh
# Builds the release assets that `gogo setup` downloads (asset names:
# cmd/gogo/setup_release.go). The GitHub release workflow
# (.github/workflows/release.yml) runs the same steps.
#
#   tools/release.sh [version]          everything, into build/release/<version>/
#   tools/release.sh firmware BOARD DIR  one board's firmware (sticks3, cardputer)
#   tools/release.sh cli VERSION DIR     the gogo command for every OS and CPU
#   tools/release.sh vm DIR [OS/ARCH...] the board simulator, gogo-sim, for each
#                                        target (default: every one in VM_TARGETS)
#   tools/release.sh server DIR [OS/ARCH...] the host runtime, gogo-server, for
#                                        each target (VM_TARGETS), OpenSSL linked in
#   tools/release.sh notices DIR         the license files (below)
#   tools/release.sh sums DIR            DIR/SHA256SUMS over the other files
#
# License files shipped with every release: LICENSE (gogo, BSD-3-Clause),
# THIRD_PARTY_NOTICES.md, font-licenses.zip (the console font's OFL texts,
# runtime/console/font/OFL.txt and LICENSES/), and LICENSE-APACHE-2.0.txt,
# the Apache-2.0 text of ESP-IDF, mbedTLS and the Wi-Fi libraries in the
# firmware (copied from the ESP-IDF tree by the firmware step).
#
# version defaults to `git describe --tags --always --dirty`. The firmware
# needs ESP-IDF (v6.1.1): idf.py on PATH, else $IDF_PATH/export.sh or
# ~/esp/esp-idf/export.sh is sourced. The ESP-IDF build directories go
# under $GOGO_RELEASE_WORK (default build/release-work), each started
# afresh. The gogo command is cross-compiled with GOOS/GOARCH (no cgo).
#
# gogo-sim (C, `make vm`) is built for macOS and Linux on amd64 and arm64
# as gogo-sim-<os>-<arch>, and for one release also under its old name
# gogovm-<os>-<arch> (a gogo older than gogo-server looks for that next to
# itself). gogo-server (C, `make server`) is built for the same targets as
# gogo-server-<os>-<arch>; `gogo run` finds it next to the gogo command.
# The compiler for a target is $CC_<os>_<arch> if set (e.g.
# CC_linux_arm64=aarch64-linux-gnu-gcc), else on macOS `clang -arch` for
# both darwin targets, else on Linux `cc` for the host's own CPU. The
# Linux gogo-sim is linked statically. gogo-server links OpenSSL
# $OPENSSL_VERSION statically, built from its source for the target
# (downloaded once into $GOGO_RELEASE_WORK, checked against
# OPENSSL_SHA256): macOS has no OpenSSL of its own and a Linux one would
# tie the binary to a distribution's libssl; the C library stays the
# system's (dynamic on Linux: glibc's resolver). The release gogo-sim is
# built without the tls port (it needs ESP-IDF's mbedTLS source): build it
# from source for HTTPS in the simulator. Both are built with -Wno-error,
# and in a full release they are best-effort: one this host cannot build
# is left out with a warning (the workflow builds all four of each).
set -eu
cd "$(dirname "$0")/.."
repo=$(pwd)

BOARDS="sticks3 cardputer"
TARGETS="darwin/amd64 darwin/arm64 linux/amd64 linux/arm64 windows/amd64 windows/arm64"
VM_TARGETS="darwin/amd64 darwin/arm64 linux/amd64 linux/arm64"
OPENSSL_VERSION=3.5.4
OPENSSL_SHA256=967311f84955316969bdb1d8d4b983718ef42338639c621ec4c34fddef355e99

die() { echo "release.sh: $*" >&2; exit 1; }

idf_env() {
    command -v idf.py >/dev/null 2>&1 && return 0
    for d in "${IDF_PATH:-}" "$HOME/esp/esp-idf"; do
        if [ -n "$d" ] && [ -f "$d/export.sh" ]; then
            # shellcheck disable=SC1091
            . "$d/export.sh" >/dev/null
            return 0
        fi
    done
    die "ESP-IDF not found (idf.py, \$IDF_PATH or ~/esp/esp-idf)"
}

# firmware BOARD DIR: build the board's default firmware, copy the files
# its flasher_args.json names as DIR/BOARD-<base name>.
firmware() {
    board=$1 out=$2
    work=${GOGO_RELEASE_WORK:-$repo/build/release-work}/$board
    case $board in
    sticks3) set -- ;;
    cardputer) set -- -DGOGO_BOARD=cardputer "-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.ble;sdkconfig.cardputer" ;;
    *) die "unknown board $board (boards: $BOARDS)" ;;
    esac
    idf_env
    rm -rf "$work"
    mkdir -p "$work" "$out"
    # SDKCONFIG_DEFAULTS from the environment would replace the StickS3's
    # defaults (platform/esp32s3/CMakeLists.txt): a release takes none.
    env -u SDKCONFIG_DEFAULTS idf.py -C platform/esp32s3 -B "$work" "-DSDKCONFIG=$work/sdkconfig" "$@" build
    # Test-only switches never ship (the provisioning dry run writes nothing).
    if grep -Eq '^CONFIG_GOGO_PROV_(DRYRUN|TEST_ENTER)=y' "$work/sdkconfig"; then
        die "$board: the build has a test-only switch on (CONFIG_GOGO_PROV_DRYRUN / _TEST_ENTER)"
    fi
    fa=$work/flasher_args.json
    # The files flasher_args.json names, one per line.
    files=$(python3 -c 'import json,sys; print("\n".join(json.load(open(sys.argv[1]))["flash_files"].values()))' "$fa")
    [ -n "$files" ] || die "$fa names no files"
    cp "$fa" "$out/$board-flasher_args.json"
    [ -n "${IDF_PATH:-}" ] || die "IDF_PATH is not set after sourcing ESP-IDF's export.sh (needed for its LICENSE)"
    cp "$IDF_PATH/LICENSE" "$out/LICENSE-APACHE-2.0.txt"
    grep -q "Apache License" "$out/LICENSE-APACHE-2.0.txt" || die "$IDF_PATH/LICENSE is not the Apache License"
    for f in $files; do
        cp "$work/$f" "$out/$board-$(basename "$f")"
    done
    # shellcheck disable=SC2086 # one line, the names split on whitespace
    echo "firmware $board: $(echo $files | tr '\n' ' ')"
}

# cli VERSION DIR
cli() {
    v=$1 out=$2
    mkdir -p "$out"
    for t in $TARGETS; do
        os=${t%/*} arch=${t#*/} ext=
        [ "$os" = windows ] && ext=.exe
        CGO_ENABLED=0 GOOS=$os GOARCH=$arch go build -trimpath -ldflags "-s -w -X main.version=$v" \
            -o "$out/gogo-$os-$arch$ext" ./cmd/gogo
        echo "cli gogo-$os-$arch$ext"
    done
}

# vm_cc OS ARCH: the C compiler command for a gogovm target, or nothing.
vm_cc() {
    os=$1 arch=$2
    eval "cc=\${CC_${os}_${arch}:-}"
    if [ -n "$cc" ]; then echo "$cc"; return; fi
    host_arch=$(uname -m)
    case $host_arch in x86_64|amd64) host_arch=amd64 ;; aarch64|arm64) host_arch=arm64 ;; esac
    case $os/$(uname -s) in
    darwin/Darwin)
        a=$arch; [ "$a" = amd64 ] && a=x86_64
        echo "clang -arch $a -mmacosx-version-min=11.0" ;;
    linux/Linux)
        [ "$arch" = "$host_arch" ] && echo "${CC:-cc}" ;;
    esac
}

# vm DIR [OS/ARCH...]: returns 1 on any failure (callers may run it with
# set -e off, as the full release does, so each step checks its status).
vm() {
    out=$1; shift
    # shellcheck disable=SC2086 # one target per word
    [ $# -gt 0 ] || set -- $VM_TARGETS
    mkdir -p "$out" || return 1
    for t in "$@"; do
        os=${t%/*} arch=${t#*/}
        case " $VM_TARGETS " in *" $t "*) ;; *) die "no gogovm for $t (targets: $VM_TARGETS)" ;; esac
        cc=$(vm_cc "$os" "$arch")
        [ -n "$cc" ] || die "cannot build gogovm-$os-$arch on $(uname -s) $(uname -m): set CC_${os}_${arch} to a C compiler for it"
        # -Wno-error: a new compiler's warning must not stop a release.
        flags="-g0 -Wno-error"
        [ "$os" = linux ] && flags="$flags -static"
        work=${GOGO_RELEASE_WORK:-$repo/build/release-work}/vm-$os-$arch
        rm -rf "$work" || return 1
        # MBEDTLS_DIR points nowhere: no tls port (above).
        make -s BUILD="$work" CC="$cc" EXTRA_CFLAGS="$flags" MBEDTLS_DIR=/nonexistent "$work/gogovm" || return 1
        cp "$work/gogovm" "$out/gogo-sim-$os-$arch" || return 1
        cp "$work/gogovm" "$out/gogovm-$os-$arch" || return 1
        echo "vm gogo-sim-$os-$arch gogovm-$os-$arch"
    done
}

# openssl_static OS ARCH CC: OpenSSL's static libraries for the target,
# built once under $GOGO_RELEASE_WORK; prints the install prefix.
openssl_static() {
    os=$1 arch=$2 cc=$3
    base=${GOGO_RELEASE_WORK:-$repo/build/release-work}
    prefix=$base/openssl-$OPENSSL_VERSION-$os-$arch
    if [ -f "$prefix/lib/libssl.a" ] && [ -f "$prefix/lib/libcrypto.a" ]; then echo "$prefix"; return 0; fi
    tarball=$base/openssl-$OPENSSL_VERSION.tar.gz
    mkdir -p "$base" || return 1
    if [ ! -f "$tarball" ]; then
        curl -fsSL -o "$tarball.part" "https://github.com/openssl/openssl/releases/download/openssl-$OPENSSL_VERSION/openssl-$OPENSSL_VERSION.tar.gz" >&2 || return 1
        mv "$tarball.part" "$tarball" || return 1
    fi
    if command -v sha256sum >/dev/null 2>&1; then got=$(sha256sum "$tarball" | cut -d' ' -f1); else got=$(shasum -a 256 "$tarball" | cut -d' ' -f1); fi
    [ "$got" = "$OPENSSL_SHA256" ] || { echo "release.sh: $tarball: checksum $got, want $OPENSSL_SHA256" >&2; return 1; }
    src=$base/openssl-src-$os-$arch
    rm -rf "$src" && mkdir -p "$src" && tar -xzf "$tarball" -C "$src" --strip-components 1 || return 1
    case $os/$arch in
    darwin/amd64) target=darwin64-x86_64-cc; extra=-mmacosx-version-min=11.0; ccx=clang ;;
    darwin/arm64) target=darwin64-arm64-cc; extra=-mmacosx-version-min=11.0; ccx=clang ;;
    linux/amd64) target=linux-x86_64; extra=; ccx=$cc ;;
    linux/arm64) target=linux-aarch64; extra=; ccx=$cc ;;
    *) echo "release.sh: no OpenSSL target for $os/$arch" >&2; return 1 ;;
    esac
    jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)
    # shellcheck disable=SC2086 # $extra is empty or one flag
    (cd "$src" && CC="$ccx" ./Configure "$target" no-shared no-tests no-docs no-apps no-module \
        --prefix="$prefix" --libdir=lib $extra >&2 && make -s -j"$jobs" >&2 && make -s install_sw >&2) || return 1
    echo "$prefix"
}

# server DIR [OS/ARCH...]: gogo-server for each target, as vm (above).
server() {
    out=$1; shift
    # shellcheck disable=SC2086 # one target per word
    [ $# -gt 0 ] || set -- $VM_TARGETS
    mkdir -p "$out" || return 1
    for t in "$@"; do
        os=${t%/*} arch=${t#*/}
        case " $VM_TARGETS " in *" $t "*) ;; *) die "no gogo-server for $t (targets: $VM_TARGETS)" ;; esac
        cc=$(vm_cc "$os" "$arch")
        [ -n "$cc" ] || die "cannot build gogo-server-$os-$arch on $(uname -s) $(uname -m): set CC_${os}_${arch} to a C compiler for it"
        ossl=$(openssl_static "$os" "$arch" "$cc") || return 1
        libs="$ossl/lib/libssl.a $ossl/lib/libcrypto.a"
        [ "$os" = linux ] && libs="$libs -ldl -lpthread"
        work=${GOGO_RELEASE_WORK:-$repo/build/release-work}/server-$os-$arch
        rm -rf "$work" || return 1
        make -s BUILD="$work" CC="$cc" EXTRA_CFLAGS="-g0 -Wno-error" PEER_TLS_CFLAGS="-I$ossl/include" \
            PEER_TLS_LIBS="$libs" "$work/gogo-server" || return 1
        cp "$work/gogo-server" "$out/gogo-server-$os-$arch" || return 1
        echo "server gogo-server-$os-$arch"
    done
}

# api_version VERSION: a release tag's X.Y.Z (vX.Y.Z, or vX.Y.Z-rc1,
# -beta2, ...) must be the embedding API's version in
# runtime/include/gogo.h (GOGO_VERSION_MAJOR, _MINOR, _PATCH), which
# gogo_version() reports. Versions that are not release tags (git
# describe output, vX.Y.Z-N-gHASH[-dirty], or "dev") are not checked.
api_version() {
    xyz=$(printf '%s\n' "$1" | sed -n 's/^v\([0-9][0-9]*\.[0-9][0-9]*\.[0-9][0-9]*\)\(-[A-Za-z][A-Za-z0-9.]*\)\{0,1\}$/\1/p')
    [ -n "$xyz" ] || return 0
    h=$(awk '/^#define GOGO_VERSION_(MAJOR|MINOR|PATCH) / { v = v sep $3; sep = "." } END { print v }' runtime/include/gogo.h)
    [ "$h" = "$xyz" ] || die "release $1, but runtime/include/gogo.h says GOGO_VERSION $h: set GOGO_VERSION_MAJOR/MINOR/PATCH"
}

# notices DIR
notices() {
    mkdir -p "$1"
    out=$(cd "$1" && pwd)
    cp LICENSE THIRD_PARTY_NOTICES.md "$out/"
    rm -f "$out/font-licenses.zip"
    (cd runtime/console/font && zip -qX -r "$out/font-licenses.zip" OFL.txt LICENSES)
    echo "notices LICENSE THIRD_PARTY_NOTICES.md font-licenses.zip"
}

# sums DIR
sums() {
    out=$1
    if command -v sha256sum >/dev/null 2>&1; then sha="sha256sum"; else sha="shasum -a 256"; fi
    # shellcheck disable=SC2012,SC2086 # plain asset names; $sha may be "shasum -a 256"
    (cd "$out" && rm -f SHA256SUMS && list=$(ls | LC_ALL=C sort) && sums=$(echo "$list" | xargs $sha) &&
        printf '%s\n' "$sums" > SHA256SUMS)
    echo "sums $out/SHA256SUMS"
}

case ${1:-} in
firmware) [ $# -eq 3 ] || die "usage: tools/release.sh firmware BOARD DIR"; firmware "$2" "$3" ;;
cli) [ $# -eq 3 ] || die "usage: tools/release.sh cli VERSION DIR"; cli "$2" "$3" ;;
vm) [ $# -ge 2 ] || die "usage: tools/release.sh vm DIR [OS/ARCH...]"; shift; vm "$@" ;;
server) [ $# -ge 2 ] || die "usage: tools/release.sh server DIR [OS/ARCH...]"; shift; server "$@" ;;
notices) [ $# -eq 2 ] || die "usage: tools/release.sh notices DIR"; notices "$2" ;;
sums) [ $# -eq 2 ] || die "usage: tools/release.sh sums DIR"; sums "$2" ;;
-*) die "usage: tools/release.sh [version] | firmware BOARD DIR | cli VERSION DIR | vm DIR [OS/ARCH...] | server DIR [OS/ARCH...] | notices DIR | sums DIR" ;;
*)
    v=${1:-$(git describe --tags --always --dirty)}
    case $v in
    ""|.*|*/*|*[!A-Za-z0-9._-]*) die "bad version \"$v\" (letters, digits, . _ -; not starting with .)" ;;
    esac
    api_version "$v"
    out=$repo/build/release/$v
    rm -rf "$out"
    mkdir -p "$out"
    for b in $BOARDS; do firmware "$b" "$out"; done
    cli "$v" "$out"
    # gogo-sim and gogo-server are best-effort, as in the release workflow:
    # one that cannot be built here is left out, with a warning.
    for t in $VM_TARGETS; do
        ( vm "$out" "$t" ) || echo "release.sh: warning: gogo-sim-${t%/*}-${t#*/} not built" >&2
        ( server "$out" "$t" ) || echo "release.sh: warning: gogo-server-${t%/*}-${t#*/} not built" >&2
    done
    notices "$out"
    sums "$out"
    echo "release $v: $out"
    ls -l "$out"
    ;;
esac
