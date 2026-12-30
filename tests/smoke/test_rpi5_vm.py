# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Jaume Puig
#
# scripts/rpi5-vm, which makes a machine's SD card from a Raspberry Pi OS
# image: here from a small image made with mtools, so that nothing is
# downloaded and nothing boots. Needs mtools.

import lzma
import subprocess
import sys
import tempfile
import unittest
import urllib.request
from pathlib import Path
from unittest import mock

from test_rpi5_boot import (HAVE_MTOOLS, ROOT, load_script, make_card,
                            read_card_file)

vm = load_script(ROOT / "scripts" / "rpi5-vm")
FILES = {"config.txt": b"arm_64bit=1\n", "user-data": b"#cloud-config\n"}


class Temporary(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)


@unittest.skipUnless(HAVE_MTOOLS, "needs mtools")
class Card(Temporary):
    def setUp(self):
        super().setUp()
        self.image = self.tmp / "os.img"
        self.card = self.tmp / "card.img"
        patch = mock.patch.object(vm, "log")
        patch.start()
        self.addCleanup(patch.stop)

    def pack(self, files):
        make_card(self.image, files)
        packed = self.tmp / "os.img.xz"
        packed.write_bytes(lzma.compress(self.image.read_bytes()))
        return packed

    def test_card_from_a_compressed_image(self):
        vm.make_card(self.card, self.pack(FILES))
        self.assertEqual(self.card.stat().st_size, vm.CARD_SIZE)
        self.assertEqual(read_card_file(self.card, "user-data"), vm.USER_DATA)
        self.assertEqual(read_card_file(self.card, "config.txt"),
                         FILES["config.txt"] + vm.CONFIG)

    def test_no_card_from_an_image_without_cloud_init(self):
        make_card(self.image, {"config.txt": b""})
        with self.assertRaisesRegex(vm.BootError, "cloud-init"):
            vm.make_card(self.card, self.image)
        self.assertEqual(list(self.tmp.glob("card.img*")), [])

    def test_no_card_from_a_download_with_another_hash(self):
        packed = self.pack(FILES)
        Path(f"{packed}.sha256").write_text("0" * 64 + "  os.img.xz\n")
        with mock.patch.object(vm, "LATEST", packed.as_uri()), \
                self.assertRaisesRegex(vm.BootError, "SHA-256"):
            vm.make_card(self.card, None)
        self.assertEqual(list(self.tmp.glob("card.img*")), [])


class Redirects(unittest.TestCase):
    def test_no_redirect_away_from_https(self):
        request = urllib.request.Request("https://example.org/latest")
        with self.assertRaisesRegex(vm.BootError, "https"):
            vm.HttpsOnly().redirect_request(
                request, None, 302, "Found", {}, "http://example.org/os")
        self.assertIsNotNone(vm.HttpsOnly().redirect_request(
            request, None, 302, "Found", {}, "https://example.org/os"))


class Options(unittest.TestCase):
    def test_the_user_s_options_win(self):
        cases = [
            ([], ["-m", "-audio", "-accel"]),
            (["--accel", "tcg"], ["-m", "-audio"]),
            (["-M", "raspi5b,accel=tcg"], ["-m", "-audio"]),
            (["--machine", "raspi5b,secure=on"], ["-m", "-audio"]),
            (["-icount", "shift=auto"], ["-m", "-audio"]),
            (["-audio", "none"], ["-m", "-accel"]),
            (["-M", "raspi5b,secure=yes"], ["-m", "-audio"]),
        ]
        with mock.patch.object(sys, "platform", "darwin"), \
                mock.patch.object(vm, "virtualization_error",
                                  return_value=None):
            for options, chosen in cases:
                with self.subTest(options=options):
                    self.assertEqual(
                        vm.host_options("qemu", options)[::2], chosen)


@unittest.skipUnless(sys.platform == "darwin", "host-tools is for macOS")
class HostTools(Temporary):
    def test_a_directory_not_made_here_is_refused(self):
        (self.tmp / "mine").write_text("")
        proc = subprocess.run([ROOT / "scripts" / "host-tools", self.tmp],
                              capture_output=True, check=False)
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn(b"was not made here", proc.stderr)
        self.assertEqual([p.name for p in self.tmp.iterdir()], ["mine"])


if __name__ == "__main__":
    unittest.main()
