#!/usr/bin/env python3
"""Export the color photos in a Photo! DX save or flash cartridge dump as PNG files."""

import argparse
import sys
from pathlib import Path

from PIL import Image

ROLL_SIZE = 0x20000
SLOTS = 30
INDEX_OFFSET = 0x11B2
INDEX_MAGIC_OFFSET = INDEX_OFFSET + SLOTS
WIDTH, HEIGHT = 128, 112
IMAGE_SIZE = WIDTH * HEIGHT // 4
MARKER_OFFSET = 0xFEB
SETTINGS_SLOT, SETTINGS_SLOT_MARKER = 1, 0xD0
LEVELS = (255, 170, 85, 0)


def record_offset(slot):
    return ((slot >> 1) + 1) * 0x2000 + (slot & 1) * 0x1000


def read_marker(roll, slot):
    """Return (channel, group) for a color channel, or None."""
    offset = SETTINGS_SLOT_MARKER if slot == SETTINGS_SLOT else record_offset(slot) + MARKER_OFFSET
    marker = roll[offset:offset + 7]
    if marker[:4] != b"RGB\x01" or marker[4] not in (1, 2, 3):
        return None
    return marker[4], marker[5] | marker[6] << 8


def color_groups(roll):
    """Return the red, green and blue slots of every complete color photo, in roll order."""
    index = roll[INDEX_OFFSET:INDEX_OFFSET + SLOTS]
    groups = {}
    for slot in sorted((s for s in range(SLOTS) if index[s] < SLOTS), key=lambda s: index[s]):
        marker = read_marker(roll, slot)
        if marker:
            groups.setdefault(marker[1], []).append((marker[0], slot))
    return [[slot for _, slot in sorted(group)] for group in groups.values()
            if sorted(channel for channel, _ in group) == [1, 2, 3]]


def decode_channel(roll, slot):
    tiles = roll[record_offset(slot):record_offset(slot) + IMAGE_SIZE]
    pixels = bytearray(WIDTH * HEIGHT)
    for y in range(HEIGHT):
        for x in range(WIDTH):
            row = (y // 8 * (WIDTH // 8) + x // 8) * 16 + y % 8 * 2
            bit = 7 - x % 8
            level = (tiles[row] >> bit & 1) | (tiles[row + 1] >> bit & 1) << 1
            pixels[y * WIDTH + x] = LEVELS[level]
    return Image.frombytes("L", (WIDTH, HEIGHT), bytes(pixels))


def rolls(data):
    """Yield (name, roll) for the camera roll of a save, or each used flash roll of a cartridge dump."""
    if len(data) < ROLL_SIZE:
        raise ValueError("expected a 128 KiB save or a flash cartridge dump")
    if len(data) < 2 * ROLL_SIZE:
        candidates = [("camera", 0)]
    else:
        candidates = [(f"flash{n}", n * ROLL_SIZE) for n in range(1, len(data) // ROLL_SIZE)]
    for name, offset in candidates:
        roll = data[offset:offset + ROLL_SIZE]
        if roll[INDEX_MAGIC_OFFSET:INDEX_MAGIC_OFFSET + 5] == b"Magic":
            yield name, roll


def export(source, directory, scale=1):
    written = []
    for name, roll in rolls(source.read_bytes()):
        for number, slots in enumerate(color_groups(roll), 1):
            image = Image.merge("RGB", [decode_channel(roll, slot) for slot in slots])
            if scale > 1:
                image = image.resize((WIDTH * scale, HEIGHT * scale), Image.Resampling.NEAREST)
            directory.mkdir(parents=True, exist_ok=True)
            path = directory / f"{source.stem}-{name}-{number:02}.png"
            image.save(path)
            written.append(path)
    return written


def scale_value(text):
    value = int(text)
    if not 1 <= value <= 16:
        raise argparse.ArgumentTypeError("choose a scale from 1 to 16")
    return value


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="128 KiB camera save, or a flash cartridge dump with its stored rolls")
    parser.add_argument("-o", "--output", type=Path, default=Path("."), help="folder for the PNG files (default: current folder)")
    parser.add_argument("-s", "--scale", type=scale_value, default=1, help="whole-number enlargement, 1 to 16 (default: 1)")
    options = parser.parse_args()
    try:
        written = export(options.source, options.output, options.scale)
    except (OSError, ValueError) as error:
        sys.exit(f"{options.source}: {error}")
    for path in written:
        print(path)
    if not written:
        sys.exit(f"{options.source}: no color photos found")


if __name__ == "__main__":
    main()
