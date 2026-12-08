#!/bin/sh
# doom-shot.sh - headless Doom round trip.
#
# Usage: doom-shot.sh <iso> <disk> <serial> <sock> \
#                     <game-ppm> <menu-ppm> <restored-ppm>
#
# Boots the gfx-apps flavor into the VGA text shell, starts the built-in Doom
# app, lets the attract-mode demo reach the level, opens the pause menu with
# a real Escape keypress, walks to "Quit Game", and checks that the shell gets
# the console back.  The WAD is fetched by the Makefile rule, never committed.

set -eu

iso=${1:?usage: doom-shot.sh <iso> <disk> <serial> <sock> <game> <menu> <restored>}
disk=${2:?missing rootfs disk}
serial=${3:?missing serial log}
sock=${4:?missing monitor socket}
game_ppm=${5:?missing game ppm}
menu_ppm=${6:?missing menu ppm}
restored_ppm=${7:?missing restored ppm}
qemu=${QEMU:-qemu-system-i386}
# Doom pins itself to the BSP, so an SMP run also proves the AP park/unpark
# around the VBE thunk leaves the render loop alone.
smp=${SMP_CPUS:-1}

rm -f "$serial" "$sock" "$game_ppm" "$menu_ppm" "$restored_ppm"

"$qemu" -cdrom "$iso" -hda "$disk" -display none -no-reboot -smp "$smp" \
    -audiodev none,id=doom-audio -device AC97,audiodev=doom-audio \
    -serial "file:$serial" \
    -monitor "unix:$sock,server,nowait" &

pid=$!
cleanup() {
    kill "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

fail() {
    echo "doom: FAIL $1" >&2
    tail -100 "$serial" 2>/dev/null || true
    exit 1
}

wait_marker() {
    marker=$1
    wanted=${2:-1}
    waited=0
    while [ "$waited" -lt 320 ]; do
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

send_text() {
    for key in "$@"; do
        monitor "sendkey $key"
        sleep 0.25
    done
}

shot() {
    monitor "screendump $1"
    sleep 0.5
}

wait_marker "shell starting"

# The monitor socket appears a moment after the shell banner.
waited=0
while [ ! -S "$sock" ] && [ "$waited" -lt 40 ]; do
    sleep 0.25
    waited=$((waited + 1))
done

send_text d o o m ret
wait_marker "APP launch name=doom"
wait_marker "I_InitGraphics: Scaling factor"

# The title screen runs for 170 tics, then the attract-mode demo starts.  The
# demo is the deterministic frame: it always shows a level and the status bar.
sleep 10
shot "$game_ppm"

# The AC'97 codec must have probed and the demo must have triggered at least
# one DMX effect; otherwise the port is silently mute.
wait_marker "8086:2415" 1
wait_marker "sfx start" 1
wait_marker "music e1m" 1

# Relative mouse motion must reach the engine as ev_mouse.  No click here:
# during the attract demo any button starts a new game and derails the rest
# of the round trip.
monitor "mouse_move 25 0"
wait_marker "mouse dx=" 1

# Escape opens the pause menu over the frozen demo; this is the proof that
# real PS/2 key events reach the engine's DG_GetKey().
monitor "sendkey esc"
sleep 1
shot "$menu_ppm"

# Main menu order: New Game, Options, Load Game, Save Game, Read This!,
# Quit Game.  Five downs plus Enter lands on the quit confirmation.
i=0
while [ "$i" -lt 5 ]; do
    monitor "sendkey down"
    sleep 0.25
    i=$((i + 1))
done
monitor "sendkey ret"
sleep 0.5
monitor "sendkey y"

wait_marker "APP exit name=doom"
shot "$restored_ppm"

python3 tools/check_doom.py game "$game_ppm" || exit 1
python3 tools/check_doom.py menu "$menu_ppm" || exit 1
python3 tools/check_gfx_text_mode.py "$restored_ppm" restored

echo "doom: PASS"
