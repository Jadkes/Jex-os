#!/bin/sh
# gfx-console-shot.sh - boot the gfx shell flavor, capture its text console,
# and verify the rendered glyphs headlessly.
#
# Usage: gfx-console-shot.sh <iso> <disk> <serial-log> <ppm-out> <monitor-sock> [help-ppm-out]
#
# The shell marker is the cue that the console backend has taken over from
# the selftest pattern.  When a help PPM path is supplied, the script also
# types `help` and captures the scrolled console.  No display is opened, so
# this works over SSH.

set -eu

iso=${1:?usage: gfx-console-shot.sh <iso> <disk> <serial> <ppm> <sock> [help-ppm]}
disk=${2:?missing rootfs disk}
serial=${3:?missing serial log}
ppm=${4:?missing ppm output}
sock=${5:?missing monitor socket}
help_ppm=${6:-}
qemu=${QEMU:-qemu-system-i386}

rm -f "$serial" "$ppm" "$sock"
[ -z "$help_ppm" ] || rm -f "$help_ppm"

"$qemu" -cdrom "$iso" -hda "$disk" -display none -no-reboot \
    -serial "file:$serial" \
    -monitor "unix:$sock,server,nowait" \
    -netdev user,id=net0,hostfwd=tcp::18080-:80 \
    -device rtl8139,netdev=net0 \
    -device AC97,audiodev=audio0 -audiodev none,id=audio0 &

pid=$!
cleanup() {
    kill "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

waited=0
while [ "$waited" -lt 60 ]; do
    if ! kill -0 "$pid" 2>/dev/null; then
        echo "gfx-console: QEMU exited before the shell" >&2
        cat "$serial" >&2 2>/dev/null || true
        exit 1
    fi
    if [ -f "$serial" ] && grep -q "shell starting" "$serial"; then
        break
    fi
    sleep 1
    waited=$((waited + 1))
done

if ! grep -q "shell starting" "$serial" 2>/dev/null; then
    echo "gfx-console: shell marker not seen" >&2
    cat "$serial" >&2 2>/dev/null || true
    exit 1
fi

waited=0
while [ ! -S "$sock" ] && [ "$waited" -lt 10 ]; do
    sleep 1
    waited=$((waited + 1))
done
if [ ! -S "$sock" ]; then
    echo "gfx-console: QEMU monitor socket never appeared" >&2
    exit 1
fi

dump_screen() {
    output=$1
    printf 'screendump %s\n' "$output" | socat - "UNIX-CONNECT:$sock" >/dev/null || true
    waited=0
    while [ ! -s "$output" ] && [ "$waited" -lt 10 ]; do
        sleep 1
        waited=$((waited + 1))
    done
    if [ ! -s "$output" ]; then
        echo "gfx-console: screendump produced no PPM: $output" >&2
        exit 1
    fi
}

dump_screen "$ppm"
python3 tools/check_gfx_console.py "$ppm"

if [ -n "$help_ppm" ]; then
    sleep 2
    {
        printf 'sendkey space\n'
        sleep 1
        for key in h e l p; do
            printf 'sendkey %s\n' "$key"
            sleep 0.5
        done
        printf 'sendkey ret\n'
        sleep 3
        printf 'screendump %s\n' "$help_ppm"
    } | socat - "UNIX-CONNECT:$sock" >/dev/null || true

    waited=0
    while [ ! -s "$help_ppm" ] && [ "$waited" -lt 10 ]; do
        sleep 1
        waited=$((waited + 1))
    done
    if [ ! -s "$help_ppm" ]; then
        echo "gfx-console: help screendump produced no PPM" >&2
        exit 1
    fi
    python3 tools/check_gfx_console_help.py "$help_ppm"
fi

printf 'quit\n' | socat - "UNIX-CONNECT:$sock" >/dev/null || true
