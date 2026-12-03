#!/bin/sh
# music-shot.sh - headless music player round trip.
#
# Usage: music-shot.sh <iso> <disk> <serial> <sock> \
#                      <paused-ppm> <stopped-ppm> <restored-ppm>
#
# Boots the gfx-apps flavor, launches `music`, selects the alphabetically
# last track (test.mp3, a four-second clip), starts playback, seeks to the
# middle by clicking the progress bar, pauses, screenshots, stops, then quits.
#
# The short clip matters: decoding runs at real time because the decoder is
# paced by the AC'97 ring, so a real song would make this take minutes.  The
# null audiodev still advances the voice timer, so the path under test is the
# same one a real backend uses.

set -eu

iso=${1:?usage: music-shot.sh <iso> <disk> <serial> <sock> <paused> <stopped> <restored>}
disk=${2:?missing rootfs disk}
serial=${3:?missing serial log}
sock=${4:?missing monitor socket}
paused_ppm=${5:?missing paused ppm}
stopped_ppm=${6:?missing stopped ppm}
restored_ppm=${7:?missing restored ppm}
qemu=${QEMU:-qemu-system-i386}
smp=${SMP_CPUS:-1}

rm -f "$serial" "$sock" "$paused_ppm" "$stopped_ppm" "$restored_ppm"

# out.mixing-engine=off keeps the AC'97 voice at the programmed 44.1 kHz even
# with a null backend; with QEMU's mixer in the path the stream runs fast.
"$qemu" -cdrom "$iso" -hda "$disk" -display none -no-reboot -smp "$smp" \
    -serial "file:$serial" \
    -monitor "unix:$sock,server,nowait" \
    -device AC97,audiodev=audio0 \
    -audiodev none,id=audio0,out.mixing-engine=off &

pid=$!
cleanup() {
    kill "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

fail() {
    echo "music: FAIL $1" >&2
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

send_text() {
    for key in "$@"; do
        monitor "sendkey $key"
        sleep 0.3
    done
}

click() {
    monitor "mouse_button 1"
    sleep 0.3
    monitor "mouse_button 0"
    sleep 0.3
}

# Absolute pointer targeting with a tracked position.  One PS/2 packet moves
# at most 127 per axis, so long walks are split; clipping at the screen edge
# means the park loop below leaves the pointer at exactly (0,0).
at_x=0
at_y=0

goto_xy() {
    target_x=$1
    target_y=$2
    delta_x=$((target_x - at_x))
    delta_y=$((target_y - at_y))

    while [ "$delta_x" -ne 0 ] || [ "$delta_y" -ne 0 ]; do
        step_x=0
        step_y=0
        if [ "$delta_x" -gt 0 ]; then
            step_x=$((delta_x < 127 ? delta_x : 127))
        elif [ "$delta_x" -lt 0 ]; then
            step_x=$((delta_x > -127 ? delta_x : -127))
        fi
        if [ "$delta_y" -gt 0 ]; then
            step_y=$((delta_y < 127 ? delta_y : 127))
        elif [ "$delta_y" -lt 0 ]; then
            step_y=$((delta_y > -127 ? delta_y : -127))
        fi
        monitor "mouse_move $step_x $step_y"
        at_x=$((at_x + step_x))
        at_y=$((at_y + step_y))
        delta_x=$((delta_x - step_x))
        delta_y=$((delta_y - step_y))
        sleep 0.3
    done
}

click_at() {
    goto_xy "$1" "$2"
    click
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

wait_marker "shell starting"

waited=0
while [ ! -S "$sock" ] && [ "$waited" -lt 40 ]; do
    sleep 0.25
    waited=$((waited + 1))
done
[ -S "$sock" ] || fail "QEMU monitor socket never appeared"

sleep 1

send_text m u s i c ret
wait_marker "APP launch name=music"
wait_marker "MUSIC active"
wait_marker "MUSIC tracks="
wait_marker "PLAYER task pid="

# The decoder must live away from the shell when a second CPU exists.
expected_cpu=0
if [ "$smp" -gt 1 ]; then
    expected_cpu=1
fi
wait_marker "PLAYER decode cpu=$expected_cpu"

# Park the pointer at (0,0).  QEMU caps one PS/2 packet at 127, so walk it
# home in steps; the screen is 640x480 and clipping makes extra steps free.
i=0
while [ "$i" -lt 6 ]; do
    monitor "mouse_move -127 -127"
    sleep 0.3
    i=$((i + 1))
done
at_x=0
at_y=0

# The list is sorted, but rootfs/ can hold any number of real tracks, so ask
# the app's own list where the short clip landed instead of assuming a row.
row=$(grep -a 'MUSIC track ' "$serial" | awk '$5 == "test.mp3" { print $4; exit }')
[ -n "$row" ] || fail "test.mp3 is not in the track list"

# Click the first row, which proves the list hit-test through real pointer
# input, then walk down with the keyboard.  The keyboard route also works
# when the clip is outside the visible window, where it scrolls the list.
click_at 190 69
wait_marker "MUSIC down x=190 y=69"
wait_marker "MUSIC select index=0 name="

i=0
while [ "$i" -lt "$row" ]; do
    monitor "sendkey down"
    sleep 0.2
    i=$((i + 1))
done
wait_marker "MUSIC select index=$row name=test.mp3"

# Visual row of the selection: the app scrolls so the last visible slot
# holds it once the index passes the window (14 rows of 26 px in 372 px).
list_rows=$(((372 - 8) / 26))
visual_row=$row
if [ "$visual_row" -ge "$list_rows" ]; then
    visual_row=$((list_rows - 1))
fi

# Play button centre (444,268).
click_at 444 268
wait_marker "MUSIC down x=444 y=268"
wait_marker "MUSIC play path=test.mp3"
wait_marker "PLAYER start path=test.mp3"

sleep 1

# Seek to the middle of the bar: x = 392 + 224/2 = 504, y = 177.
click_at 504 177
wait_marker "MUSIC down x=504 y=177"
wait_marker "MUSIC seek ms="
wait_marker "PLAYER seek ms="

# Pause on the same button.  A second "MUSIC down" at this coordinate is the
# proof the pointer stayed put while the app was decoding.
click_at 444 268
wait_marker "MUSIC down x=444 y=268" 2
wait_marker "PLAYER paused"

sleep 0.5
dump_screen "$paused_ppm"
python3 tools/check_music.py paused "$paused_ppm" "$visual_row"

# Resume from the pause loop, then stop.  A resume proves the pause wait
# releases the decoder rather than merely muting the ring.
click_at 444 268
wait_marker "MUSIC down x=444 y=268" 3
wait_marker "PLAYER resumed"

# Stop button centre (564,268).
click_at 564 268
wait_marker "MUSIC down x=564 y=268"
wait_marker "PLAYER stopped"

sleep 0.5
dump_screen "$stopped_ppm"
python3 tools/check_music.py stopped "$stopped_ppm" "$visual_row"

# Press and release Shift inside the app before quitting.  Its break code is
# 0xAA, which the keyboard driver also filters as the controller's self-test
# reply; when that filter swallowed it, shift_held stayed set and every later
# shell keystroke came out uppercase.  The relaunch below catches that.
monitor "sendkey shift"
sleep 0.3

monitor "sendkey esc"
wait_marker "MUSIC exit"
wait_marker "APP exit name=music status=0"

dump_screen "$restored_ppm"
python3 tools/check_gfx_text_mode.py "$restored_ppm" restored

# Lowercase only: "MUSIC" matches no command and this would time out.
send_text m u s i c ret
wait_marker "APP launch name=music" 2
wait_marker "MUSIC active" 2
monitor "sendkey esc"
wait_marker "APP exit name=music status=0" 2

printf 'quit\n' | socat - "UNIX-CONNECT:$sock" >/dev/null || true
printf 'music: PASS\n'
