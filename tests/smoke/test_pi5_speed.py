# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Jaume Puig
#
# speed/pi5-speed: the limit that a calibration leaves behind, and what its
# library says of a virtual CPU that did not run.

import importlib.machinery
import importlib.util
import io
import json
import os
import platform
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest import mock

from test_hello import ROOT


def load_script():
    """speed/pi5-speed as a module, leaving no bytecode beside it"""
    loader = importlib.machinery.SourceFileLoader(
        "pi5_speed", str(ROOT / "speed" / "pi5-speed"))
    spec = importlib.util.spec_from_loader("pi5_speed", loader)
    module = importlib.util.module_from_spec(spec)
    with mock.patch.object(sys, "dont_write_bytecode", True):
        loader.exec_module(module)
    return module


speed = load_script()


class CalibrateTest(unittest.TestCase):

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.state = Path(tmp.name)
        self.control = self.state / "control"

    def calibrate(self, bench):
        with redirect_stdout(io.StringIO()), \
             mock.patch.object(speed, "bench", bench), \
             mock.patch.object(speed, "read_status",
                               return_value={"speed": 100.0}), \
             mock.patch.object(speed.time, "sleep"):
            speed.calibrate(self.state, "ssh", 1)

    def test_shares(self):
        """At 0.9 of the processor, twice a Pi 5's result: 0.45 is a Pi 5"""
        speed.set_speed(self.state, 0.4, 7.0)
        before = self.control.read_text()
        self.calibrate(lambda _ssh, name, _runs: [2.0 * speed.PI5[name]])
        shares = json.loads((self.state / "shares.json").read_text())
        self.assertEqual({name: found["share"] for name, found in
                          shares.items()}, {"int": 0.45, "fp": 0.45})
        self.assertEqual(self.control.read_text(), before)

    def test_fails_midway(self):
        """The limit is again what it was, also none"""
        def fail(_ssh, _name, _runs):
            self.assertIn("0.9", self.control.read_text())
            raise OSError("no guest")
        for share in 0.4, 1:
            with self.subTest(share):
                speed.set_speed(self.state, share)
                before = self.control.read_text()
                with self.assertRaises(OSError):
                    self.calibrate(fail)
                self.assertEqual(self.control.read_text(), before)
        self.control.unlink()
        with self.assertRaises(OSError):
            self.calibrate(fail)
        self.assertEqual(float(self.control.read_text().split()[0]), 1)


@unittest.skipUnless(sys.platform == "darwin" and platform.machine() == "arm64"
                     and shutil.which("clang"), "needs a Mac's clang")
class MeasureTest(unittest.TestCase):

    def measure(self, stop, times, calm=0):
        """What the library says of a virtual CPU that is stopped for @stop
        seconds in each of so many, at 0.3 of the processor, and that is not
        for @calm more"""
        with tempfile.TemporaryDirectory() as tmp:
            state = Path(tmp)
            subprocess.run(
                ["clang", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-Wno-gnu-folding-constant", "-I", ROOT / "speed", "-o",
                 state / "fake", ROOT / "tests/smoke/fake-hypervisor.c"],
                check=True)
            speed.set_speed(state, 0.3)
            with subprocess.Popen([state / "fake"], env=dict(
                    os.environ, VCPU_SPEED_CONTROL=str(state / "control"),
                    VCPU_SPEED_STATUS=str(state / "status"))) as proc:
                try:
                    speed.measure(state)
                    for _ in range(times):
                        time.sleep(1 - stop)
                        proc.send_signal(signal.SIGSTOP)
                        time.sleep(stop)
                        proc.send_signal(signal.SIGCONT)
                    time.sleep(calm)
                    ended = speed.measure(state)
                    time.sleep(1.5)
                    return ended, speed.measure(state)
                finally:
                    proc.kill()

    def test_stall(self):
        """All that was lost counts, and is forgotten with the measurement"""
        during, after = self.measure(0.1, 3)
        self.assertGreater(during["stalled_percent"], 7)
        self.assertGreater(during["worst_second_percent"], 7)
        self.assertGreater(during["longest_stall_ms"], 99)
        self.assertLess(after["stalled_percent"], during["stalled_percent"])
        self.assertLess(after["longest_stall_ms"], 99)

    def test_one_stall(self):
        """The worst second tells of one that is little of the whole"""
        during, _ = self.measure(0.1, 1, calm=6)
        self.assertGreater(during["worst_second_percent"], 7)
        self.assertGreater(during["worst_second_percent"],
                           2 * during["stalled_percent"])


if __name__ == "__main__":
    unittest.main()
