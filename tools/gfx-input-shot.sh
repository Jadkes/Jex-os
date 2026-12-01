#!/bin/sh
# gfx-input-shot.sh - headless PS/2 mouse verification for the graphics build.
#
# Usage: gfx-input-shot.sh <iso> <disk> <serial-log> <monitor-sock> \
#                          <moved-ppm> <restored-ppm>
#
# The gfx-input flavor holds LFB while its selftest drains the shared input
# queue.  This script injects relative motion and button changes through the
# QEMU monitor, then checks the pointer outline in two screendumps.

set -eu

iso=${1:?usage: gfx-input-shot.sh <iso> <disk> <serial> <sock> <moved> <restored>}
disk=${2:?missing rootfs disk}
serial=${3:?missing serial log}
sock=${4:?missing monitor socket}
moved=${5:?missing moved ppm}
restored=${6:?missing restored ppm}
qemu=${QEMU:-qemu-system-i386}

rm -f "$serial" "$sock" "$moved" "$restored"

"$qemu" -cdrom "$iso" -hda "$disk" -display none -no-reboot -smp 1 \
    -serial "file:$serial" \
    -monitor "unix:$sock,server,nowait" &

pid=$!
cleanup() {
    kill "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

fail() {
    echo "gfx-input: FAIL $1" >&2
    cat "$serial" >&2 2>/dev/null || true
    exit 1
}

wait_marker() {
    marker=$1
    wanted=${2:-1}
    waited=0
    while [ "$waited" -lt 240 ]; do
        if ! kill -0 "$pid" 2>/dev/null; then
            fail "QEMU exited before $marker"
        fi
        if grep -q "GFXRT FAIL" "$serial" 2>/dev/null; then
            fail "kernel selftest failed while awaiting $marker"
        fi
        count=$(grep -ac "$marker" "$serial" 2>/dev/null) || count=0
        if [ "$count" -ge "$wanted" ]; then
            return 0
        fi
        sleep 0.25
        waited=$((waited + 1))
    done
    fail "marker not seen: $marker (got $count)"
}

monitor() {
    printf '%s\n' "$1" | socat - "UNIX-CONNECT:$sock" >/dev/null || \
        fail "monitor command failed: $1"
}

dump_screen() {
    output=$1
    printf 'screendump %s\n' "$output" | socat - "UNIX-CONNECT:$sock" >/dev/null || true
    waited=0
    while [ ! -s "$output" ] && [ "$waited" -lt 40 ]; do
        sleep 0.25
        waited=$((waited + 1))
    done
    [ -s "$output" ] || fail "screendump produced no PPM: $output"
}

last_pointer_position() {
    sed -n 's/.*INPUT mouse dx=[^ ]* dy=[^ ]* x=\([0-9][0-9]*\) y=\([0-9][0-9]*\).*/\1 \2/p' \
        "$serial" | tail -1
}

# A single monitor move can split into several packets (QEMU caps deltas at
# 127), so wait for the reported position to change rather than for a count.
wait_pointer_change() {
    old_x=$1
    old_y=$2
    waited=0
    while [ "$waited" -lt 240 ]; do
        if ! kill -0 "$pid" 2>/dev/null; then
            fail "QEMU exited while waiting for the pointer to move"
        fi
        position=$(last_pointer_position)
        set -- $position
        if [ $# -eq 2 ] && { [ "$1" -ne "$old_x" ] || [ "$2" -ne "$old_y" ]; }; then
            return 0
        fi
        sleep 0.25
        waited=$((waited + 1))
    done
    fail "pointer did not move from ($old_x,$old_y)"
}

wait_marker "GFXRT gfx-active"

monitor "mouse_move 150 100"
wait_marker "INPUT mouse" 1
set -- $(last_pointer_position)
[ $# -eq 2 ] || fail "could not parse first pointer position"
x1=$1
y1=$2
echo "gfx-input: first pointer at ($x1,$y1)"
dump_screen "$moved"
python3 tools/check_gfx_pointer.py "$moved" "$x1" "$y1"

monitor "mouse_move 100 -80"
wait_pointer_change "$x1" "$y1"
set -- $(last_pointer_position)
[ $# -eq 2 ] || fail "could not parse second pointer position"
x2=$1
y2=$2
echo "gfx-input: second pointer at ($x2,$y2)"
[ "$x1" -ne "$x2" ] || [ "$y1" -ne "$y2" ] || fail "pointer did not move"
dump_screen "$restored"
python3 tools/check_gfx_pointer.py "$restored" "$x2" "$y2"
python3 tools/check_gfx_pointer.py "$restored" "$x1" "$y1" absent

monitor "mouse_button 1"
wait_marker "INPUT button pressed=1"
monitor "mouse_button 0"
wait_marker "INPUT button pressed=0"

wait_marker "GFXRT PASS"
printf 'quit\n' | socat - "UNIX-CONNECT:$sock" >/dev/null || true
echo "gfx-input: PASS"
