# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Jaume Puig
"""Boot the image of scripts/rpi5-image, without an application, to a shell
(make check-image)."""

import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CARD_SIZE = 256 << 20       # QEMU takes a power of two
SECONDS = 300


class ImageTest(unittest.TestCase):
    def read_until(self, proc, pattern):
        seen = b""
        while not re.search(pattern, seen):
            chunk = proc.stdout.read1(65536)
            self.assertTrue(chunk, f"no {pattern!r}: {seen[-2000:]!r}")
            seen += chunk
        return seen

    def use(self, card):
        """Boot @card, log in, try to write, power off; return the output"""
        with subprocess.Popen(
                [sys.executable, ROOT / "scripts/rpi5-boot", card,
                 "--no-reboot", "--", "-nic", "user"],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT) as proc:
            timer = threading.Timer(SECONDS, proc.terminate)
            timer.start()
            try:
                self.read_until(proc, rb"login: ")
                proc.stdin.write(b"root\n")
                proc.stdin.flush()
                self.read_until(proc, rb"# ")
                proc.stdin.write(
                    b"touch /written; ip -4 -o addr show eth0; poweroff\n")
                proc.stdin.flush()
                return self.read_until(proc, rb"Power down")
            finally:
                timer.cancel()
                proc.terminate()

    def test_boots_to_a_shell(self):
        image = Path(os.environ["IMAGE"])
        with tempfile.TemporaryDirectory() as directory:
            card = Path(directory, "card.img")
            shutil.copyfile(image, card)
            os.truncate(card, CARD_SIZE)
            output = self.use(card)
            self.assertIn(b"Read-only file system", output)
            self.assertIn(b"inet 10.0.2.", output)
            # Nothing writes to the card, so its power can be cut
            with open(card, "rb") as after:
                self.assertTrue(
                    after.read(image.stat().st_size) == image.read_bytes(),
                    "the card has changed")
