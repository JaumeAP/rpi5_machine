# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Jaume Puig
#
# scripts/rpi5-vm, which makes a machine's SD card from a Raspberry Pi OS
# image: here from a small image made with mtools, so that nothing is
# downloaded and nothing boots. Needs mtools.

import importlib.machinery
import importlib.util
import lzma
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from test_rpi5_boot import HAVE_MTOOLS, fat_files, mtools

SCRIPT = Path(__file__).resolve().parents[2] / "scripts" / "rpi5-vm"
SECTOR = 512
START, SECTORS = 2048, 32768


def load_script():
    """scripts/rpi5-vm as a module, leaving no bytecode beside it or
    beside the rpi5-boot it loads"""
    loader = importlib.machinery.SourceFileLoader("rpi5_vm", str(SCRIPT))
    spec = importlib.util.spec_from_loader(loader.name, loader)
    module = importlib.util.module_from_spec(spec)
    with mock.patch.object(sys, "dont_write_bytecode", True):
        loader.exec_module(module)
    return module


vm = load_script()


def make_image(path, files):
    """An image at @path with one FAT partition that holds @files"""
    with open(path, "wb") as image:
        image.truncate((START + SECTORS) * SECTOR)
        image.seek(446)
        image.write(struct.pack("<4xB3xII", 0x0c, START, SECTORS))
        image.seek(510)
        image.write(b"\x55\xaa")
    spec = f"{path}@@{START * SECTOR}"
    mtools("mformat", "-i", spec, "-T", str(SECTORS), "::")
    fat_files(spec, files, path.parent)


@unittest.skipUnless(HAVE_MTOOLS, "needs mtools")
class Card(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        self.image = self.tmp / "os.img"
        self.card = self.tmp / "card.img"

    def read(self, name):
        boot = vm.rpi5_boot
        return boot.BootFs(str(self.card),
                           boot.fat_partitions(str(self.card))[0]).read(name)

    def test_card_from_a_compressed_image(self):
        make_image(self.image, {"config.txt": b"arm_64bit=1\n",
                                "user-data": b"#cloud-config\n"})
        packed = self.tmp / "os.img.xz"
        packed.write_bytes(lzma.compress(self.image.read_bytes()))
        with mock.patch.object(vm, "log"):
            vm.make_card(self.card, packed)
        self.assertEqual(self.card.stat().st_size, vm.CARD_SIZE)
        self.assertEqual(self.read("user-data"), vm.USER_DATA)
        self.assertEqual(self.read("config.txt"),
                         b"arm_64bit=1\n" + vm.CONFIG)

    def test_no_card_from_an_image_without_cloud_init(self):
        make_image(self.image, {"config.txt": b""})
        with self.assertRaisesRegex(vm.BootError, "cloud-init"):
            vm.make_card(self.card, self.image)
        self.assertEqual(list(self.tmp.glob("card.img*")), [])


if __name__ == "__main__":
    unittest.main()
