#!/bin/sh
# gfx-shot.sh - boot the gfx ISO, capture a PPM, and verify it.
#
# Usage: gfx-shot.sh <iso> <serial-log> <ppm-out> <monitor-sock>
#
# QEMU runs with no display so this stays usable over SSH and in CI.  The
# kernel prints "[GFX] selftest PASS" after drawing the test pattern; only
# then is the screen worth capturing.

set -eu

iso=${1:?usage: gfx-shot.sh <iso> <serial-log> <ppm-out> <monitor-sock>}
serial=${2:?missing serial log}
ppm=${3:?missing ppm output}
sock=${4:?missing monitor socket}
qemu=${QEMU:-qemu-system-i386}

rm -f "$serial" "$ppm" "$sock"

"$qemu" -cdrom "$iso" -display none -no-reboot \
    -serial "file:$serial" \
    -monitor "unix:$sock,server,nowait" &

pid=$!
cleanup() {
    kill "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

waited=0
while [ "$waited" -lt 60 ]; do
    if ! kill -0 "$pid" 2>/dev/null; then
        echo "gfx-shot: QEMU exited before the selftest" >&2
        cat "$serial" >&2 2>/dev/null || true
        exit 1
    fi
    if [ -f "$serial" ] && grep -q "GFX] selftest" "$serial"; then
        break
    fi
    sleep 1
    waited=$((waited + 1))
done

if ! grep -q "GFX] selftest" "$serial" 2>/dev/null; then
    echo "gfx-shot: selftest marker not seen" >&2
    cat "$serial" >&2 2>/dev/null || true
    exit 1
fi

waited=0
while [ ! -S "$sock" ] && [ "$waited" -lt 10 ]; do
    sleep 1
    waited=$((waited + 1))
done
if [ ! -S "$sock" ]; then
    echo "gfx-shot: QEMU monitor socket never appeared" >&2
    exit 1
fi

printf 'screendump %s\nquit\n' "$ppm" | socat - "UNIX-CONNECT:$sock" || true

waited=0
while [ ! -s "$ppm" ] && [ "$waited" -lt 10 ]; do
    sleep 1
    waited=$((waited + 1))
done
if [ ! -s "$ppm" ]; then
    echo "gfx-shot: screendump produced no PPM" >&2
    exit 1
fi

grep "GFX]" "$serial" || true
python3 tools/check_gfx_ppm.py "$ppm"
