#!/bin/sh
# gfx-apps-shot.sh - headless Phase-5 app round trip.
#
# Usage: gfx-apps-shot.sh <iso> <disk> <serial-log> <monitor-sock> \
#                         <paint-ppm> <cleared-ppm> <restored-ppm> <demo-ppm>
#
# Boots the gfx-apps flavor into the normal VGA text shell, types `paint`,
# injects a real PS/2 mouse stroke, clicks the toolbar Clear and Quit
# buttons, then launches the widget-gallery `demo` app and quits again.  All
# mode transitions are driven by the shell, never by the boot path.

set -eu

iso=${1:?usage: gfx-apps-shot.sh <iso> <disk> <serial> <sock> <paint> <cleared> <restored> <demo>}
disk=${2:?missing rootfs disk}
serial=${3:?missing serial log}
sock=${4:?missing monitor socket}
paint_ppm=${5:?missing paint ppm}
cleared_ppm=${6:?missing cleared ppm}
restored_ppm=${7:?missing restored ppm}
demo_ppm=${8:?missing demo ppm}
qemu=${QEMU:-qemu-system-i386}
# The app path parks APs around the real-mode VBE thunk, so it is worth
# running this with more than one CPU: a fixed-IPI aimed at the wrong LAPIC
# hangs gfx_mode_enter() before the app ever starts.
smp=${SMP_CPUS:-1}

rm -f "$serial" "$sock" "$paint_ppm" "$cleared_ppm" "$restored_ppm" "$demo_ppm"

"$qemu" -cdrom "$iso" -hda "$disk" -display none -no-reboot -smp "$smp" \
    -serial "file:$serial" \
    -monitor "unix:$sock,server,nowait" &

pid=$!
cleanup() {
    kill "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

fail() {
    echo "gfx-apps: FAIL $1" >&2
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
        count=$(grep -ac "$marker" "$serial" 2>/dev/null) || count=0
        if [ "$count" -ge "$wanted" ]; then
            return 0
        fi
        sleep 0.25
        waited=$((waited + 1))
    done
    fail "marker not seen: $marker (got ${count:-0})"
}

monitor() {
    printf '%s\n' "$1" | socat - "UNIX-CONNECT:$sock" >/dev/null || \
        fail "monitor command failed: $1"
}

count_marker() {
    count=$(grep -ac "$1" "$serial" 2>/dev/null) || count=0
    echo "$count"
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

send_text() {
    for key in "$@"; do
        monitor "sendkey $key"
        sleep 0.3
    done
}

wait_marker "shell starting"

waited=0
while [ ! -S "$sock" ] && [ "$waited" -lt 40 ]; do
    sleep 0.25
    waited=$((waited + 1))
done
[ -S "$sock" ] || fail "QEMU monitor socket never appeared"

sleep 1

# Ask the shell to launch the paint app.
send_text p a i n t ret
wait_marker "APP launch name=paint"
wait_marker "PAINT active"

# Pick red, then draw a real stroke.  Walk the pointer home in single-packet
# steps: QEMU caps a PS/2 delta at 127 and keeps any remainder pending, so a
# big negative move followed immediately by a positive one merges the two and
# the positive part is swallowed by the clamp at 0.  Five -127 steps reach
# (0,0) from anywhere on the 640x480 screen without ever leaving a remainder.
send_text 2
wait_marker "PAINT color 1"
moves=1
while [ "$moves" -le 5 ]; do
    monitor "mouse_move -127 -127"
    wait_marker "PAINT pointer" "$moves"
    moves=$((moves + 1))
done
wait_marker "PAINT pointer x=0 y=0"
monitor "mouse_move 100 100"
wait_marker "PAINT pointer x=100 y=100"
monitor "mouse_button 1"
wait_marker "PAINT down x=100 y=100"
monitor "mouse_move 80 60"
wait_marker "PAINT pointer x=180 y=160"
monitor "mouse_button 0"
wait_marker "PAINT up x=180 y=160"

dump_screen "$paint_ppm"
python3 tools/check_gfx_apps.py paint "$paint_ppm"

# Keep the app busy after the screenshot.  A scheduler that wedges under
# load stops emitting pointer markers even though the stroke captured
# above looked correct.
base=$(count_marker "PAINT pointer")
moves=0
while [ "$moves" -lt 4 ]; do
    monitor "mouse_move 15 10"
    moves=$((moves + 1))
    wait_marker "PAINT pointer" "$((base + moves))"
    sleep 0.5
done

# Leave through the app's own toolbar buttons, not a keyboard shortcut: Clear
# and Quit only fire if the pointer-up reaches lg_ui_dispatch, so this is the
# regression for an app that dropped button releases.
#
# The liveness loop above ends at (240,200).  Move to the Clear centre
# (425,32) in two steps because QEMU caps a PS/2 delta at 127.
monitor "mouse_move 127 -127"
wait_marker "PAINT pointer x=367 y=73"
monitor "mouse_move 58 -41"
wait_marker "PAINT pointer x=425 y=32"
monitor "mouse_button 1"
wait_marker "PAINT down x=425 y=32"
monitor "mouse_button 0"
wait_marker "PAINT clear"
sleep 1

dump_screen "$cleared_ppm"
python3 tools/check_gfx_apps.py paint-cleared "$cleared_ppm"

# Quit sits at (540,32), one short move to the right of Clear.
monitor "mouse_move 115 0"
wait_marker "PAINT pointer x=540 y=32"
monitor "mouse_button 1"
wait_marker "PAINT down x=540 y=32"
monitor "mouse_button 0"
wait_marker "PAINT exit"
wait_marker "APP exit name=paint status=0"

dump_screen "$restored_ppm"
python3 tools/check_gfx_text_mode.py "$restored_ppm" restored

sleep 1

# Second app: the same widget set, no paint code involved.
send_text d e m o ret
wait_marker "APP launch name=demo"
wait_marker "DEMO active"

dump_screen "$demo_ppm"
python3 tools/check_gfx_apps.py demo "$demo_ppm"

monitor "sendkey esc"
wait_marker "DEMO exit"
wait_marker "APP exit name=demo status=0"

printf 'quit\n' | socat - "UNIX-CONNECT:$sock" >/dev/null || true
printf 'gfx-apps: PASS\n'
