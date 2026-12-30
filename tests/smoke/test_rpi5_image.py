# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Jaume Puig
"""scripts/rpi5-image unpacks only the saved build the repository names"""

import hashlib
import os
import shutil
import subprocess
import tarfile
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[2] / "scripts" / "rpi5-image"
ARCHIVE = "rpi5-image-cache.tar"


@unittest.skipUnless(shutil.which("sha256sum"), "no sha256sum")
class FetchTest(unittest.TestCase):

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        for name in ("repo/scripts", "repo/image", "bin", "saved"):
            (self.tmp / name).mkdir(parents=True)
        self.script = shutil.copy(SCRIPT, self.tmp / "repo" / "scripts")
        (self.tmp / "saved" / "object").write_text("compiled")
        self.release = self.tmp / ARCHIVE
        with tarfile.open(self.release, "w") as tar:
            for name in ("downloads", "ccache", "buildroot"):
                tar.add(self.tmp / "saved", name)
        # In place of curl: what comes after -o gets the release's file
        curl = self.tmp / "bin" / "curl"
        curl.write_text('#!/bin/sh\nwhile [ "$1" != -o ]; do shift; done\n'
                        f'cp "{self.release}" "$2"\n')
        curl.chmod(0o755)

    def fetch(self, digest):
        if digest:
            (self.tmp / "repo" / "image" / "cache.sha256").write_text(
                f"{digest}  {ARCHIVE}\n")
        path = f"{self.tmp / 'bin'}{os.pathsep}{os.environ['PATH']}"
        return subprocess.run(
            [self.script, "fetch", str(self.tmp / "out")], check=False,
            capture_output=True, env=dict(os.environ, PATH=path)).returncode

    def unpacked(self):
        return sorted(path.name for path in (self.tmp / "out").iterdir()
                      if path.is_dir())

    def test_named(self):
        digest = hashlib.sha256(self.release.read_bytes()).hexdigest()
        self.assertEqual(self.fetch(digest), 0)
        self.assertEqual(self.unpacked(), ["ccache", "downloads"])

    def test_not_named(self):
        for digest in (None, "0" * 64):
            self.assertNotEqual(self.fetch(digest), 0)
            self.assertEqual(self.unpacked(), [])


if __name__ == "__main__":
    unittest.main()
