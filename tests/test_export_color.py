"""Run from the repository root: python3 -m unittest discover tests"""

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from PIL import Image

EXPORTER = Path(__file__).resolve().parent.parent / "utils" / "export_color.py"
ROLL = 0x20000
# Camera level 0 is a full component and level 3 is none.
RED, GREEN, BLUE = (0, 3, 3), (3, 0, 3), (3, 3, 0)
DIM_YELLOW = (1, 2, 3)


def paint(roll, slot, level, corner):
    """Fill a photo with one level, except its top-left pixel."""
    start = 0x2000 + slot * 0x1000
    roll[start:start + 3584] = bytes([255 * (level & 1), 255 * (level >> 1)]) * 1792
    for plane in (0, 1):
        roll[start + plane] = roll[start + plane] & 0x7F | (corner >> plane & 1) << 7


def tag(roll, slot, channel, group):
    offset = 0xD0 if slot == 1 else 0x2000 + slot * 0x1000 + 0xFEB
    roll[offset:offset + 7] = b"RGB\x01" + bytes([channel, group & 255, group >> 8])


def make_roll(photos):
    """photos: slot lists in roll order, each with the group's colors and ID, or None for an ordinary photo."""
    roll = bytearray(ROLL)
    index = bytearray(b"\xff" * 30)
    order = 0
    for slots, color, corner, group in photos:
        for channel, slot in enumerate(slots, 1):
            index[slot] = order
            order += 1
            paint(roll, slot, color[channel - 1], corner[channel - 1])
            if group is not None:
                tag(roll, slot, channel, group)
    roll[0x11B2:0x11B2 + 30] = index
    roll[0x11D0:0x11D5] = b"Magic"
    return roll


class ExportColor(unittest.TestCase):
    def export(self, data, *options):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        source = Path(folder.name) / "photo.sav"
        source.write_bytes(data)
        output = Path(folder.name) / "out"
        result = subprocess.run([sys.executable, EXPORTER, source, "-o", output, *options], capture_output=True, text=True)
        images = {}
        for path in sorted(output.glob("*.png")) if output.exists() else []:
            with Image.open(path) as image:
                images[path.name] = image.convert("RGB")
        return result, images

    def test_save(self):
        roll = make_roll([([9, 1, 4], DIM_YELLOW, BLUE, 0x1234), ([2], RED, RED, None), ([0, 29, 3], GREEN, RED, 5)])
        result, images = self.export(roll)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(list(images), ["photo-camera-01.png", "photo-camera-02.png"])
        first, second = images.values()
        self.assertEqual(first.size, (128, 112))
        self.assertEqual(first.getpixel((0, 0)), (0, 0, 255))
        self.assertEqual(first.getpixel((127, 111)), (170, 85, 0))
        self.assertEqual(second.getpixel((0, 0)), (255, 0, 0))
        self.assertEqual(second.getpixel((1, 0)), (0, 255, 0))

    def test_flash_dump(self):
        dump = bytearray(b"\xff" * (8 * ROLL))
        dump[3 * ROLL:4 * ROLL] = make_roll([([4, 17, 9], RED, RED, 7)])
        result, images = self.export(dump, "--scale", "4")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(list(images), ["photo-flash3-01.png"])
        self.assertEqual(images["photo-flash3-01.png"].size, (512, 448))
        self.assertEqual(images["photo-flash3-01.png"].getpixel((511, 447)), (255, 0, 0))

    def test_incomplete_duplicate_and_deleted_groups(self):
        missing = make_roll([([4, 17], RED, RED, 7)])
        duplicate = make_roll([([4, 17, 9], RED, RED, 7)])
        tag(duplicate, 9, 2, 7)
        deleted = make_roll([([4, 17, 9], RED, RED, 7)])
        deleted[0x11B2 + 17] = 255
        for roll in (missing, duplicate, deleted):
            result, images = self.export(roll)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("no color photos found", result.stderr)
            self.assertFalse(images)

    def test_merge_brackets(self):
        photos = [([n * 3, n * 3 + 1, n * 3 + 2], color, color, n + 1) for n, color in
                  enumerate([(3, 3, 3), (3, 0, 2), (0, 0, 1), RED, RED, RED])]
        roll = make_roll(photos)
        # An AEB shot of three photos with its own filter changes, then three photos from Repeat.
        for photo, exposures in enumerate([(3500, 7000, 14000), (4000, 8000, 16000), (4500, 9000, 18000)] + [(4000, 8000, 16000)] * 3):
            for channel, exposure in enumerate(exposures):
                start = 0x2000 + (photo * 3 + channel) * 0x1000 + 0xECA
                roll[start:start + 2] = exposure.to_bytes(2, "big")
        result, images = self.export(roll, "--merge")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([name for name in images if "bracket" in name], ["photo-camera-bracket-01.png"])
        self.assertEqual(len(images), 7)
        self.assertEqual(images["photo-camera-bracket-01.png"].getpixel((60, 60)), (85, 170, 85))
        self.assertEqual(len(self.export(roll)[1]), 6)

    def test_short_file(self):
        result, images = self.export(bytes(0x8000))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("128 KiB save", result.stderr)
        self.assertFalse(images)


if __name__ == "__main__":
    unittest.main()
