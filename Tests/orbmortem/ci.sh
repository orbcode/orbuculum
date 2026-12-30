#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
#
# Everything that can be tested without hardware, for use from CI or before a release, and with --hardware what
# needs it as well.
#
#   Tests/orbmortem/ci.sh [--quick] [--no-reference] [--no-sanitize | --sanitize-only] [--keep] [--hardware=<target>]
#                         [<directory for the builds>]
#
# 1: A build with the Arm reference decoder (OpenCSD) in it, and the whole of the test suite run on that; every
#    capture, every generated trace (about 175,000 of them), and both decoders compared on all of the ones that the
#    reference decoder can be expected to agree about. The OpenCSD release pinned below is downloaded, checked
#    against its hash, built with its own makefile and left in <directory>/opencsd, where the next run finds it.
#
# 2: A build with the address and undefined behaviour sanitizers on, and what a plain 'meson test' does run on
#    that, so that accesses out of bounds and the like which happen not to crash are found.
#
#   --quick          A few thousand generated traces in 1 (what a plain 'meson test' does), not all of them
#   --no-reference   Leave the reference decoder out. Nothing is then downloaded.
#   --no-sanitize    Leave 2 out
#   --sanitize-only  Leave 1 out. Nothing is then downloaded. With --no-sanitize the two halves can be run side by side.
#   --keep           Use the builds that are already there, if there are any, in place of starting again
#   --hardware=<t>   Target <t> (a profile in targets/, for example f730) is connected through an ORBTrace probe; run the tests
#                    that use it (hwtest.sh) as part of 1. Skipped, not failed, if there is no probe.
#
# The exit code is zero only if all of it passed. Logs are left in <directory>/<build>/meson-logs.
#
# From the environment;
#   MESON           meson to use                                                       [meson]
#   OPENCSD_DIR     An installed OpenCSD (1.9.0 or later) to use; nothing is then downloaded
#   SETUP_ARGS      More arguments for both 'meson setup's
#   TEST_ARGS       More arguments for both 'meson test's, for example --num-processes 2

set -u

HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
MESON=${MESON:-meson}
LEVEL=full
REFERENCE=enabled
OPENCSD_VERSION=1.9.0
OPENCSD_HASH=dd797682cdf31234515649d2ea3d289c3ab519af3fbcd58938f483de9a64dd9d
OPENCSD_URL=https://github.com/Linaro/OpenCSD/archive/refs/tags/v$OPENCSD_VERSION.tar.gz
FULL=1
SANITIZE=1
KEEP=0
HARDWARE=
ROOT=

for a in "$@"; do
    case "$a" in
        --quick)        LEVEL=quick ;;
        --no-reference) REFERENCE=disabled ;;
        --no-sanitize)  SANITIZE=0 ;;
        --sanitize-only) FULL=0 ;;
        --keep)         KEEP=1 ;;
        --hardware=*)   HARDWARE=${a#--hardware=} ;;
        -h|--help)      sed -n '3,/^$/p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        -*)             echo "Unknown option $a" >&2; exit 2 ;;
        *)              ROOT=$a ;;
    esac
done

if [ $FULL = 0 ] && [ $SANITIZE = 0 ]; then
    echo "--no-sanitize and --sanitize-only together leave nothing to run" >&2
    exit 2
fi

ROOT=${ROOT:-$REPO/build-ci}
RESULT=0
SUMMARY=()

stage() {
    # stage <name> <test timeout multiplier> <meson setup arguments...>
    local name=$1 mult=$2
    shift 2
    local dir=$ROOT/$name

    echo
    echo "==== $name: $*"

    if [ $KEEP = 0 ]; then
        rm -rf "$dir"
    fi

    if [ ! -f "$dir/build.ninja" ]; then
        # shellcheck disable=SC2086
        if ! "$MESON" setup "$dir" "$REPO" "$@" ${SETUP_ARGS:-}; then
            SUMMARY+=("$name: FAILED to configure")
            RESULT=1
            return
        fi
    fi

    if ! "$MESON" compile -C "$dir"; then
        SUMMARY+=("$name: FAILED to build")
        RESULT=1
        return
    fi

    if [ "$REFERENCE" = enabled ] && [ "$name" = full ] && [ ! -x "$dir/ocsdflow" ] && [ ! -x "$dir/ocsdflow.exe" ]; then
        SUMMARY+=("$name: FAILED, the reference decoder was asked for and has not been built")
        RESULT=1
        return
    fi

    # Only what is ours; the subprojects have tests of their own, which are not what is being asked about
    # shellcheck disable=SC2086
    if "$MESON" test -C "$dir" --suite orbuculum --print-errorlogs -t "$mult" ${TEST_ARGS:-}; then
        SUMMARY+=("$name: passed")
    else
        SUMMARY+=("$name: FAILED, see $dir/meson-logs/testlog.txt")
        RESULT=1
    fi
}

fetch_reference() {
    # Leaves OPENCSD_DIR naming an installed OpenCSD, fetching and building the pinned release if there is not one
    local dir=$ROOT/opencsd/$OPENCSD_VERSION work

    if [ -n "${OPENCSD_DIR:-}" ]; then
        return 0
    fi

    OPENCSD_DIR=$dir

    if [ -f "$dir/lib/libopencsd_c_api.a" ]; then
        return 0
    fi

    echo
    echo "==== reference decoder: OpenCSD $OPENCSD_VERSION"
    work=$(mktemp -d) || return 1

    curl -fsSL --retry 3 -o "$work/opencsd.tar.gz" "$OPENCSD_URL" &&
        echo "$OPENCSD_HASH  $work/opencsd.tar.gz" | sha256sum -c - &&
        tar -xzf "$work/opencsd.tar.gz" -C "$work" &&
        make -C "$work/OpenCSD-$OPENCSD_VERSION/decoder/build/linux" -j"$(nproc)" libs >"$work/build.log" 2>&1 &&
        rm -rf "$dir" && mkdir -p "$dir/lib" "$dir/include" &&
        cp "$work/OpenCSD-$OPENCSD_VERSION"/decoder/lib/builddir/*.a "$dir/lib" &&
        cp -r "$work/OpenCSD-$OPENCSD_VERSION/decoder/include/opencsd" "$dir/include"
    local r=$?

    [ $r = 0 ] || tail -n 30 "$work/build.log" 2>/dev/null
    rm -rf "$work"
    return $r
}

REFERENCE_ARGS=()

if [ $FULL = 0 ]; then
    REFERENCE=disabled
fi

if [ "$REFERENCE" = enabled ]; then
    if fetch_reference; then
        REFERENCE_ARGS=("-Dreference_decoder_dir=$OPENCSD_DIR")
    else
        SUMMARY+=("reference decoder: FAILED to fetch or build OpenCSD $OPENCSD_VERSION")
        RESULT=1
        REFERENCE=disabled
    fi
fi

if [ $FULL = 1 ]; then
    stage full 1 "${REFERENCE_ARGS[@]}" -Dreference_decoder=$REFERENCE -Dorbmortem_tests=$LEVEL -Dorbmortem_hardware=$HARDWARE
fi

if [ $SANITIZE = 1 ]; then
    # Leaks are not what is being looked for, and there are known ones at exit. Anything else stops the run there.
    export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:abort_on_error=1}
    export UBSAN_OPTIONS=${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=1}
    stage sanitize 10 -Db_sanitize=address,undefined -Db_lundef=false -Dreference_decoder=disabled -Dorbmortem_tests=quick
fi

echo
echo "==== Summary"
printf '%s\n' "${SUMMARY[@]}"
exit $RESULT
