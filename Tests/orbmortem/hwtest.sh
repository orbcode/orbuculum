#!/bin/bash
#
# The orbmortem tests that need hardware. Runs the flow test image on a real target, in every configuration of its
# trace source, and checks what orbmortem makes of the trace; from a recording, and live as it would be used.
# With -u the captures in data/ (used by the offline 'meson test') are replaced.
#
# Needs: an ORBTrace probe wired to the target (debug + parallel trace), arm-none-eabi-gcc/gdb,
#        blackmagic (the hosted Black Magic Debug App, used as gdb server) and a built orbuculum tree.
#
# The image runs from RAM so target flash is untouched. The target is reset at the end.
#
# What is target specific is in targets/<target>.sh. These, from the environment, override it;
#   TRACE_SETUP    gdb command (from Support/gdbtrace.init) to set up the trace port
#   ORBTRACE_ARGS  arguments to orbtrace to configure the probe
#   MAKE_ARGS      arguments to the image build, for example RAM_ORIGIN=0x20010000 CPU=cortex-m4
#   TRACE_PROTO    trace protocol for orbmortem
#   SPEC_DEPTH     maximum speculation depth of the trace source (normally read from the target)
# and these apply whatever the target;
#   MAX_OVERFLOWS  trace overflows to tolerate where they are to be expected (see README) [30]
#   SIM_PYTHON     python with the unicorn package, for making the reference execution [.venv/bin/python3 here if there is one, or python3]
#   OFLOW_PORT     port for orbuculum to serve the trace on                           [3402]
#   BUILD          orbuculum build directory                                          [<repo>/build]
#   GDB            gdb to use                                                         [arm-none-eabi-gdb]
#   GDBSERVER      host:port of a gdb server that is already running. If unset blackmagic is started.
#
# Exit code; 0 everything passed, 1 something failed, 77 nothing was run because there is no probe (only with -k).

set -u

HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
BUILD=${BUILD:-$REPO/build}
GDB=${GDB:-arm-none-eabi-gdb}
OFLOW_PORT=${OFLOW_PORT:-3402}
[ -z "${SIM_PYTHON:-}" ] && [ -x "$HERE/.venv/bin/python3" ] && SIM_PYTHON=$HERE/.venv/bin/python3
SIM_PYTHON=${SIM_PYTHON:-python3}
TARGET=${TARGET:-f730}
UPDATE=0
REPEATS=1
SKIP_ABSENT=0
ASKED=""
OUT=""

usage()
{
    echo "Usage: $0 [-t <target>] [-v <variants>] [-n <repeats>] [-o <dir>] [-u] [-k]"
    echo "    -t: Target that is connected, default $TARGET. One of: $(cd "$HERE/targets" && ls | sed -n 's/\.sh$//p' | grep -v -x -E 'etm[0-9]+|mtb' | tr '\n' ' ')"
    echo "    -v: What to run, default is everything the target profile lists. For an ETMv4 target;"
    echo "          bb0   branch broadcast off (only what cannot be worked out from the image is traced)"
    echo "          bb1   branch broadcast on (the destination of every taken branch is traced)"
    echo "          rs0   as bb0, with the return stack off"
    echo "          cc    as bb0, with cycle counting on"
    echo "        and for any target;"
    echo "          w<n>  the first of those, over an <n> bit trace port"
    echo "          live  the first of those, with the interactive orbmortem taking the trace as it arrives"
    echo "    -n: Run everything this many times"
    echo "    -o: Directory to leave results in (default is a temporary one)"
    echo "    -u: Update the reference captures in $HERE/data"
    echo "    -k: If there is no probe, say so and exit with 77 (which a test harness takes to mean skipped)"
    exit 1
}

while getopts "ut:v:n:o:kh" o; do
    case $o in
        u) UPDATE=1 ;;
        t) TARGET=$OPTARG ;;
        v) ASKED=$OPTARG ;;
        n) REPEATS=$OPTARG ;;
        o) OUT=$OPTARG ;;
        k) SKIP_ABSENT=1 ;;
        *) usage ;;
    esac
done

die()
{
    echo "ERROR: $*" >&2
    exit 1
}

[ -f "$HERE/targets/$TARGET.sh" ] || die "No profile for target '$TARGET' in $HERE/targets"
. "$HERE/targets/$TARGET.sh"
[ -n "$ASKED" ] && VARIANTS=$ASKED
FIRST_VARIANT=${FAMILY_VARIANTS%% *}

for t in "$GDB" python3 make; do
    command -v "$t" >/dev/null || die "$t not found"
done

for t in orbuculum orbtrace orbmortem; do
    [ -x "$BUILD/$t" ] || die "$BUILD/$t not found, build orbuculum first (or set BUILD)"
done

# The list of probes is a table with a numbered row for each
if ! "$BUILD/orbtrace" -M -l 2>&1 | grep -q -E '^ *[0-9]+ \|'; then
    [ $SKIP_ABSENT = 1 ] && { echo "No ORBTrace probe is connected, nothing run"; exit 77; }
    die "No ORBTrace probe is connected"
fi

pgrep -x orbuculum >/dev/null && die "orbuculum is already running, stop it first so that this can have the probe"

[ -n "$OUT" ] || OUT=$(mktemp -d /tmp/orbmortem-hwtest.XXXXXX)
mkdir -p "$OUT" || exit 1
OUT=$(cd "$OUT" && pwd)

SERVERPID=""
MUXPID=""
LIVEPID=""
WIDTH=""
RESULT=0
SUMMARY=""

stop_mux()
{
    [ -n "$MUXPID" ] && kill "$MUXPID" 2>/dev/null && wait "$MUXPID" 2>/dev/null
    MUXPID=""
}

cleanup()
{
    [ -n "$LIVEPID" ] && kill "$LIVEPID" 2>/dev/null
    stop_mux
    [ -n "$SERVERPID" ] && kill "$SERVERPID" 2>/dev/null
}
trap cleanup EXIT

# Note the outcome of one check, for the summary
note()
{
    SUMMARY="$SUMMARY$(printf '  %-28s %s' "$1" "$2")"$'\n'
    [ "$2" = ok ] || RESULT=1
}

# Set the probe up for a trace port of the width given, and (re)start the mux. That runs throughout;
# recordings are taken from its network port.
set_width()
{
    [ "$WIDTH" = "$1" ] && return 0
    stop_mux
    WIDTH=$1
    "$BUILD/orbtrace" ${ORBTRACE_ARGS:-$(target_probe_args $WIDTH)} >"$OUT/probe.log" 2>&1 || { cat "$OUT/probe.log"; die "Could not configure the probe"; }
    "$BUILD/orbuculum" -M -v 2 -l $OFLOW_PORT >"$OUT/mux.log" 2>&1 &
    MUXPID=$!

    for i in $(seq 50); do
        grep -q "ORBFLOW protocol" "$OUT/mux.log" && break
        sleep 0.2
    done

    grep -q "ORBFLOW protocol" "$OUT/mux.log" || { cat "$OUT/mux.log"; die "orbuculum did not connect to the probe"; }
}

# gdb commands that get hold of the target, halted
gdb_attach()
{
    cat <<GDBEOF
set confirm off
set pagination off
target extended-remote $GDBSERVER
monitor connect_rst enable
monitor swdp_scan
attach 1
set mem inaccessible-by-default off
source $REPO/Support/gdbtrace.init
GDBEOF
}

# ---- Build the image ---------------------------------------------------------------------------
# Each target has its own, they need not be the same
make -C "$HERE/target" O=build-$TARGET $MAKE_ARGS >"$OUT/build.log" 2>&1 || { cat "$OUT/build.log"; die "Image build failed"; }
ELF=$HERE/target/build-$TARGET/flowtest.elf
SYM=$HERE/target/build-$TARGET/flowtest.sym

# ---- Probe and gdb server ----------------------------------------------------------------------
set_width $TRACE_WIDTH

if [ -z "${GDBSERVER:-}" ]; then
    command -v blackmagic >/dev/null || die "blackmagic not found (or set GDBSERVER)"
    blackmagic >"$OUT/gdbserver.log" 2>&1 &
    SERVERPID=$!
    GDBSERVER=localhost:2000
    sleep 2
    kill -0 $SERVERPID 2>/dev/null || { cat "$OUT/gdbserver.log"; die "blackmagic did not start"; }
fi

# ---- Is this the target that the profile is for? -------------------------------------------------
{
    gdb_attach
    echo 'printf "IDENT CPUID=0x%08x\n", *(unsigned int*)0xE000ED00'
    family_gdb_ident
    echo detach
} >"$OUT/ident.gdb"

timeout 60 "$GDB" -nx -batch -x "$OUT/ident.gdb" >"$OUT/ident.gdb.log" 2>&1
IDENT=$(sed -n 's/^IDENT //p' "$OUT/ident.gdb.log" | tr '\n' ' ')
[ -n "$IDENT" ] || { tail -20 "$OUT/ident.gdb.log"; die "Could not read what the target is. Is it connected, and powered?"; }

echo "==== $TARGET: $TARGET_DESC ===="
echo "$IDENT"

for kv in $IDENT; do
    eval "ID_${kv%%=*}=${kv#*=}"
done

for kv in $EXPECT_ID; do
    got=$(eval "echo \${ID_${kv%%=*}:-}")
    want=${kv#*=}
    mask=0xffffffff
    [ "${want#*/}" != "$want" ] && { mask=${want#*/}; want=${want%%/*}; }
    [ -n "$got" ] && [ $((got & mask)) = $((want & mask)) ] || die "Target says ${kv%%=*} is ${got:-not there}, the profile for $TARGET says ${kv#*=}. Wrong target or wrong profile (-t)."
done

family_ident
SPEC_DEPTH=${SPEC_DEPTH:-0}
echo "Speculation depth $SPEC_DEPTH"

REFERENCE=""
[ "$FAMILY_REFERENCE" = 1 ] && [ -x "$BUILD/ocsdflow" ] && REFERENCE=$BUILD/ocsdflow
[ -n "$REFERENCE" ] || echo "No reference decoder ($BUILD/ocsdflow; configure with -Dreference_decoder=enabled -Dreference_decoder_dir=<OpenCSD>), so no comparison with it"

# ---- Reference execution ------------------------------------------------------------------------
# What the image does when run is worked out by emulating it. That needs the unicorn package; if it is not
# installed then the stored reference will do, so long as it is for exactly this image.
TRUTH=""

if "$SIM_PYTHON" -c "import unicorn" 2>/dev/null; then
    "$SIM_PYTHON" "$HERE/sim/armsim.py" --elf "$ELF" --out "$OUT/flowtest.truth.gz" ${SIM_ARGS:-} >"$OUT/sim.log" 2>&1 || { cat "$OUT/sim.log"; die "Emulation of the image failed"; }
    TRUTH=$OUT/flowtest.truth.gz
elif cmp -s "$ELF" "$HERE/data/$DATA_PREFIX.elf" && [ -f "$HERE/data/$DATA_PREFIX.truth.gz" ]; then
    TRUTH=$HERE/data/$DATA_PREFIX.truth.gz
else
    echo "WARNING: No unicorn package for $SIM_PYTHON and the image differs from the stored one, so there will be no instruction by instruction check"
    note "reference execution" "MISSING"
fi

# ---- One run of the image, and everything that is checked about it -------------------------------
run_variant()
{
    local VARIANT=$1 TAG=$2 LASTRUN=$3
    local NAME=flowtest_$VARIANT$TAG
    local CONFIG=$VARIANT LIVE=0 W=$TRACE_WIDTH KEEP=0

    case $VARIANT in
        live) CONFIG=$FIRST_VARIANT; LIVE=1 ;;
        w[0-9]*) CONFIG=$FIRST_VARIANT; W=${VARIANT#w} ;;
    esac

    family_variant $CONFIG || die "Unknown variant $VARIANT"

    # A narrower port carries less, so more is lost
    [ $W != $TRACE_WIDTH ] && OVERFLOWS=${MAX_OVERFLOWS:-30}

    echo "==== $VARIANT$TAG ===="
    rm -f "$OUT/$NAME".* "$OUT/live.arm" "$OUT/live.ready"
    set_width $W

    local RECORD="python3 \"$HERE/oflow_capture.py\" localhost $OFLOW_PORT \"$OUT/$NAME.oflow\" & echo \$! >\"$OUT/rec.pid\""

    if [ $LIVE = 1 ]; then
        python3 "$HERE/test_live.py" --orbmortem "$BUILD/orbmortem" --protocol "$TRACE_PROTO" --elf "$ELF" \
                --server localhost:$OFLOW_PORT --spec-depth $SPEC_DEPTH \
                --arm "$OUT/live.arm" --ready "$OUT/live.ready" --save "$OUT/$NAME.live" >"$OUT/$NAME.live.log" 2>&1 &
        LIVEPID=$!
        RECORD="$RECORD; touch \"$OUT/live.arm\"; for i in \$(seq 100); do [ -f \"$OUT/live.ready\" ] && break; sleep 0.1; done"
    fi

    # Recording is started from inside gdb once the target is halted and set up, and after
    # anything from before the halt has had time to drain out of the probe, so that the
    # capture file holds the test run and nothing else.
    {
        gdb_attach
        family_gdb_tweak $CONFIG
        cat <<GDBEOF

# Get the core into a known, quiet, state whatever it was doing before
set *(unsigned int*)0xE000E010 = 0
set *(unsigned int*)0xE000E180 = 0xFFFFFFFF
set *(unsigned int*)0xE000E184 = 0xFFFFFFFF
set *(unsigned int*)0xE000E188 = 0xFFFFFFFF
set *(unsigned int*)0xE000E18C = 0xFFFFFFFF
set *(unsigned int*)0xE000E280 = 0xFFFFFFFF
set *(unsigned int*)0xE000E284 = 0xFFFFFFFF
set *(unsigned int*)0xE000E288 = 0xFFFFFFFF
set *(unsigned int*)0xE000E28C = 0xFFFFFFFF
set *(unsigned int*)0xE000ED04 = (1<<27)|(1<<25)
set *(unsigned int*)0xE000ED24 = 0
set *(unsigned int*)0xE000ED14 = 0x200
set *(unsigned int*)0xE000ED28 = 0xFFFFFFFF
set *(unsigned int*)0xE000ED2C = 0xFFFFFFFF

# The image takes faults on purpose, the debugger is not to stop for them
set *(unsigned int*)0xE000EDFC &= ~0x7F0
set \$xpsr = 0x01000000
set \$primask = 0
set \$basepri = 0
set \$faultmask = 0
set \$control = 0

file $ELF
load
${TRACE_SETUP:-$(target_trace_setup $W)}
$(type target_gdb_prepare >/dev/null 2>&1 && target_gdb_prepare)
startETM $BB
etmtweak

# Run the whole thing through once, unrecorded. Trace port framing in the probe can take a while
# to lock on after the port is first enabled, and this gives it something to chew on.
set \$sp = *(unsigned int*)&vectors
set \$pc = Reset_Handler
tbreak flowtest_done
continue

# Now the recorded run. Restarting the ETM makes sure the trace starts with everything needed to decode it. The recording
# has to be running before that is done; an ETMv3 sends its alignment synchronisation when it is enabled, not when
# the core starts to run, and without that nothing can be made of the trace until the next one is sent.
shell sleep 1; $RECORD; sleep 1
startETM $BB
etmtweak
set \$sp = *(unsigned int*)&vectors
set \$pc = Reset_Handler
tbreak flowtest_done
continue
shell sleep 1; kill \$(cat "$OUT/rec.pid"); sleep 0.5
printf "RESULT pc=0x%x done=0x%x entries=%u ticks=%u pendsv=%u svc=%u\n", \$pc, (unsigned int)flowtest_done, callLogCount, ticks, pendsvCount, svcCount
dump binary memory $OUT/$NAME.calls.bin &callLog[0] &callLog[callLogCount]
stopETM
GDBEOF

        # Last run, so put the target back the way we found it by resetting it
        [ $LASTRUN = 1 ] && echo "set *(unsigned int*)0xE000ED0C = 0x05FA0004"
        echo "detach"
    } >"$OUT/$NAME.gdb"

    timeout 120 "$GDB" -nx -batch -x "$OUT/$NAME.gdb" >"$OUT/$NAME.gdb.log" 2>&1
    kill "$(cat "$OUT/rec.pid" 2>/dev/null)" 2>/dev/null

    if ! grep RESULT "$OUT/$NAME.gdb.log"; then
        tail -20 "$OUT/$NAME.gdb.log"
        note "$VARIANT$TAG run" "FAIL (target run did not complete)"
        [ $LIVE = 1 ] && { kill $LIVEPID 2>/dev/null; LIVEPID=""; }
        return
    fi

    [ -s "$OUT/$NAME.oflow" ] || { note "$VARIANT$TAG run" "FAIL (no trace captured)"; return; }

    python3 "$HERE/check_report.py" --sym "$SYM" --make-calls "$OUT/$NAME.calls.bin" >"$OUT/$NAME.calls"

    # 1: Against what the target logged, and the reference execution
    if python3 "$HERE/run_test.py" --orbmortem "$BUILD/orbmortem" --protocol "$TRACE_PROTO" --elf "$ELF" --sym "$SYM" \
               --trace "$OUT/$NAME.oflow" --calls "$OUT/$NAME.calls" --report "$OUT/$NAME.report" \
               --max-overflows $OVERFLOWS --min-cycle-counts $CYCLES --spec-depth $SPEC_DEPTH ${TRUTH:+--truth "$TRUTH"}; then
        note "$VARIANT$TAG flow" ok
        KEEP=1
    else
        note "$VARIANT$TAG flow" FAIL
    fi

    # 2: The same without orbmortem being told about speculation, which is how it is used unless someone knows to say
    if [ $SPEC_DEPTH != 0 ]; then
        if python3 "$HERE/run_test.py" --orbmortem "$BUILD/orbmortem" --protocol "$TRACE_PROTO" --elf "$ELF" --sym "$SYM" \
                   --trace "$OUT/$NAME.oflow" --calls "$OUT/$NAME.calls" --report "$OUT/$NAME.nospec.report" \
                   --max-overflows $OVERFLOWS --min-cycle-counts $CYCLES --spec-depth 0 ${TRUTH:+--truth "$TRUTH"} >"$OUT/$NAME.nospec.log" 2>&1; then
            note "$VARIANT$TAG flow, no -S" ok
        else
            cat "$OUT/$NAME.nospec.log"
            note "$VARIANT$TAG flow, no -S" FAIL
            KEEP=0
        fi
    fi

    # 3: Against the reference decoder
    if [ -n "$REFERENCE" ]; then
        if python3 "$HERE/test_reference.py" --orbmortem "$BUILD/orbmortem" --reference "$REFERENCE" --protocol "$TRACE_PROTO" --elf "$ELF" \
                   --trace "$OUT/$NAME.oflow" --spec-depth $SPEC_DEPTH; then
            note "$VARIANT$TAG reference decoder" ok
        else
            note "$VARIANT$TAG reference decoder" FAIL
            KEEP=0
        fi
    fi

    # 4: What the interactive orbmortem made of the same run as it arrived has to be what was made of the recording
    if [ $LIVE = 1 ]; then
        wait $LIVEPID
        local rc=$?
        LIVEPID=""
        cat "$OUT/$NAME.live.log"

        if [ $rc != 0 ]; then
            note "$VARIANT$TAG interactive" FAIL
        elif cmp -s "$OUT/$NAME.live.report" "$OUT/$NAME.report"; then
            echo "Report saved from the live feed is the same as the one from the recording ($(wc -l <"$OUT/$NAME.report") lines)"
            note "$VARIANT$TAG interactive" ok
        else
            diff "$OUT/$NAME.report" "$OUT/$NAME.live.report" | head -10
            note "$VARIANT$TAG interactive" "FAIL (differs from the recording)"
        fi
    fi

    if [ $UPDATE = 1 ] && [ $KEEP = 1 ] && [ -z "$TAG" ] && echo " $UPDATE_VARIANTS " | grep -q " $VARIANT "; then
        local D=$HERE/data/${DATA_PREFIX}
        cp "$OUT/$NAME.oflow" "${D}_$VARIANT.oflow" && cp "$OUT/$NAME.calls" "${D}_$VARIANT.calls" && cp "$ELF" "$D.elf" && cp "$SYM" "$D.sym"
        [ -n "$TRUTH" ] && [ "$TRUTH" != "$D.truth.gz" ] && cp "$TRUTH" "$D.truth.gz"
        python3 "$HERE/test_symbols.py" --make-lines --elf "$ELF" --sym "$SYM" --lines "$D.lines.gz" >/dev/null
        echo "Updated reference capture ${D}_$VARIANT.*"
    fi
}

LAST=$(echo $VARIANTS | awk '{print $NF}')

for R in $(seq $REPEATS); do
    TAG=""
    [ $REPEATS != 1 ] && TAG=".$R"

    for VARIANT in $VARIANTS; do
        LASTRUN=0
        [ "$VARIANT" = "$LAST" ] && [ $R = $REPEATS ] && LASTRUN=1
        run_variant $VARIANT "$TAG" $LASTRUN
    done
done

echo "==== $TARGET summary ===="
printf '%s' "$SUMMARY"
echo "Results are in $OUT"
[ $RESULT = 0 ] && echo "PASS" || echo "FAIL"
exit $RESULT
