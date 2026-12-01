#!/bin/sh
# gfx-runtime-shot.sh - capture the phase-2 text → LFB → text round trip.
#
# Usage: gfx-runtime-shot.sh <iso> <disk> <serial-log> <monitor-sock> \
#                            <before-ppm> <active-ppm> <restored-ppm> \
#                            [active-checker]
#
# The kernel prints GFXRT markers and dwells in each mode so the host can
# take deterministic QEMU screendumps.  No GUI is opened.

set -eu

iso=${1:?usage: gfx-runtime-shot.sh <iso> <disk> <serial> <sock> <before> <active> <restored>}
disk=${2:?missing rootfs disk}
serial=${3:?missing serial log}
sock=${4:?missing monitor socket}
before=${5:?missing before ppm}
active=${6:?missing active ppm}
restored=${7:?missing restored ppm}
active_checker=${8:-tools/check_gfx_ppm.py}
qemu=${QEMU:-qemu-system-i386}
smp=${SMP_CPUS:-1}

rm -f "$serial" "$sock" "$before" "$active" "$restored"

"$qemu" -cdrom "$iso" -hda "$disk" -display none -no-reboot -smp "$smp" \
    -serial "file:$serial" \
    -monitor "unix:$sock,server,nowait" &

pid=$!
cleanup() {
    kill "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

wait_marker() {
    marker=$1
    waited=0
    while [ "$waited" -lt 240 ]; do
        if ! kill -0 "$pid" 2>/dev/null; then
            echo "gfx-runtime: QEMU exited before $marker" >&2
            cat "$serial" >&2 2>/dev/null || true
            exit 1
        fi
        if grep -q "$marker" "$serial" 2>/dev/null; then
            return 0
        fi
        if grep -q "GFXRT FAIL" "$serial" 2>/dev/null; then
            echo "gfx-runtime: kernel selftest failed while awaiting $marker" >&2
            cat "$serial" >&2 2>/dev/null || true
            exit 1
        fi
        sleep 0.25
        waited=$((waited + 1))
    done
    echo "gfx-runtime: marker not seen: $marker" >&2
    cat "$serial" >&2 2>/dev/null || true
    exit 1
}

dump_screen() {
    output=$1
    printf 'screendump %s\n' "$output" | socat - "UNIX-CONNECT:$sock" >/dev/null || true
    waited=0
    while [ ! -s "$output" ] && [ "$waited" -lt 40 ]; do
        sleep 0.25
        waited=$((waited + 1))
    done
    if [ ! -s "$output" ]; then
        echo "gfx-runtime: screendump produced no PPM: $output" >&2
        exit 1
    fi
}

wait_marker "GFXRT text-before"
dump_screen "$before"
python3 tools/check_gfx_text_mode.py "$before" before

wait_marker "GFXRT gfx-active"
dump_screen "$active"
python3 "$active_checker" "$active"

wait_marker "GFXRT text-restored"
dump_screen "$restored"
python3 tools/check_gfx_text_mode.py "$restored" restored

wait_marker "GFXRT fallback-ok"
wait_marker "GFXRT PASS"

printf 'quit\n' | socat - "UNIX-CONNECT:$sock" >/dev/null || true
printf 'gfx-runtime: PASS\n'
