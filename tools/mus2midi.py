#!/usr/bin/env python3
"""mus2midi.py - convert one MUS lump from an IWAD into a type-0 MIDI file.

Usage: mus2midi.py <iwad.wad> <lumpname> <out.mid>

This is a build-time helper: Doom's music is MUS, a synth-score format, so a
MIDI renderer (fluidsynth) needs it as SMF first.  The event decoding mirrors
Chocolate Doom's mus2mid.c, including its channel remapping and its handling
of the note-on velocity flag.
"""

import struct
import sys

MUS_PERCUSSION_CHAN = 15
MIDI_PERCUSSION_CHAN = 9

# MUS controller -> MIDI controller (0 is handled as a program change).
CONTROLLER_MAP = [0x00, 0x20, 0x01, 0x07, 0x0A, 0x0B, 0x5B, 0x5D,
                  0x40, 0x43, 0x78, 0x7B, 0x7E, 0x7F, 0x79]


def read_lump(path, name):
    data = open(path, "rb").read()
    magic, count, directory = struct.unpack_from("<4sII", data, 0)
    if magic not in (b"IWAD", b"PWAD"):
        raise ValueError("not a WAD")
    for index in range(count):
        offset, length, lump_name = struct.unpack_from(
            "<II8s", data, directory + index * 16)
        if lump_name.rstrip(b"\0").decode("latin-1").lower() == name.lower():
            return data[offset:offset + length]
    raise KeyError(name)


def vlq(value):
    out = bytearray([value & 0x7F])
    value >>= 7
    while value:
        out.insert(0, 0x80 | (value & 0x7F))
        value >>= 7
    return bytes(out)


class Midi:
    def __init__(self):
        self.track = bytearray()
        self.pending = 0
        self.channel_map = [-1] * 16
        self.velocities = [127] * 16

    def midi_channel(self, mus_channel):
        if mus_channel == MUS_PERCUSSION_CHAN:
            return MIDI_PERCUSSION_CHAN
        if self.channel_map[mus_channel] == -1:
            used = [c for c in self.channel_map if c >= 0]
            channel = max(used, default=-1) + 1
            if channel == MIDI_PERCUSSION_CHAN:
                channel += 1
            self.channel_map[mus_channel] = channel
            self.event(0xB0 | channel, 0x7B, 0)  # all notes off
        return self.channel_map[mus_channel]

    def event(self, *data):
        self.track += vlq(self.pending)
        self.pending = 0
        self.track += bytes(data)

    def end(self):
        self.track += vlq(self.pending)
        self.track += b"\xFF\x2F\x00"


def convert(mus):
    if len(mus) < 16 or mus[:4] != b"MUS\x1a":
        raise ValueError("not a MUS lump")
    score_start = struct.unpack_from("<H", mus, 6)[0]
    score_length = struct.unpack_from("<H", mus, 4)[0]
    end = score_start + score_length
    pos = score_start
    midi = Midi()

    while pos < len(mus):
        descriptor = mus[pos]
        pos += 1
        channel = midi.midi_channel(descriptor & 0x0F)
        kind = descriptor & 0x70

        if kind == 0x00:            # release key
            key = mus[pos] & 0x7F
            pos += 1
            midi.event(0x80 | channel, key, 0)
        elif kind == 0x10:          # press key
            key = mus[pos]
            pos += 1
            if key & 0x80:
                midi.velocities[channel] = mus[pos] & 0x7F
                pos += 1
            midi.event(0x90 | channel, key & 0x7F, midi.velocities[channel])
        elif kind == 0x20:          # pitch wheel
            wheel = mus[pos] * 64
            pos += 1
            midi.event(0xE0 | channel, wheel & 0x7F, (wheel >> 7) & 0x7F)
        elif kind == 0x30:          # system event
            code = mus[pos]
            pos += 1
            if 10 <= code <= 14:
                midi.event(0xB0 | channel, CONTROLLER_MAP[code], 0)
        elif kind == 0x40:          # controller / program change
            controller = mus[pos]
            value = mus[pos + 1]
            pos += 2
            if controller == 0:
                midi.event(0xC0 | channel, value & 0x7F)
            elif 1 <= controller <= 9:
                midi.event(0xB0 | channel, CONTROLLER_MAP[controller],
                           value & 0x7F)
        elif kind == 0x60:          # score end
            break
        else:
            raise ValueError(f"bad MUS event 0x{kind:02x}")

        if descriptor & 0x80:
            delay = 0
            while True:
                byte = mus[pos]
                pos += 1
                delay = delay * 128 + (byte & 0x7F)
                if not byte & 0x80:
                    break
            midi.pending += delay

        if pos > end:
            break

    midi.end()
    header = b"MThd" + struct.pack(">IHHH", 6, 0, 1, 70)
    track = b"MTrk" + struct.pack(">I", len(midi.track)) + midi.track
    return header + track


def main():
    if len(sys.argv) != 4:
        print(__doc__, file=sys.stderr)
        return 2
    wad, name, out = sys.argv[1:]
    midi = convert(read_lump(wad, name))
    open(out, "wb").write(midi)
    print(f"mus2midi: {name} -> {out} ({len(midi)} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
