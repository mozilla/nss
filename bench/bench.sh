#!/usr/bin/env bash
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at http://mozilla.org/MPL/2.0/.
#
# Build and run the NSS benchmarks. See bench/README.md.
#
# Usage: bench/bench.sh build [off|simulation|walltime|memory]
#        bench/bench.sh run [google benchmark arguments...]
#
# The build argument is the CodSpeed instrument to build for; "off" builds
# plain Google Benchmark binaries. NSS is built optimized, with debug info,
# into $DIST (default ../dist), and the benchmarks into $BENCH_BUILD_DIR
# (default out/bench).

set -e

cwd=$(cd "$(dirname "$0")/.." && pwd)
dist=${DIST:-$cwd/../dist}
builddir=${BENCH_BUILD_DIR:-$cwd/out/bench}
benchmarks=(crypto_bench ssl_bench)

case "$1" in
build)
    mode=${2:-off}
    CFLAGS="-g $CFLAGS" CXXFLAGS="-g $CXXFLAGS" \
        "$cwd/build.sh" -o --disable-tests --dist="$dist"
    cmake -S "$cwd/bench" -B "$builddir" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DNSS_DIST="$dist" -DNSS_BUILD_TYPE=Release -DCODSPEED_MODE="$mode"
    cmake --build "$builddir" -j "$(getconf _NPROCESSORS_ONLN)"
    ;;
run)
    shift
    for b in "${benchmarks[@]}"; do
        "$builddir/$b" "$@"
    done
    ;;
*)
    sed -n '8,9p' "$0" | sed 's/^# //'
    exit 2
    ;;
esac
