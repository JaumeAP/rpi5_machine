# SPDX-License-Identifier: GPL-2.0-or-later
#
# The machine on a Mac's own cores (-accel hvf). CI's macOS runner may lack
# Hypervisor.framework, so run it by hand too, on a Mac with Apple silicon:
# 'make check-smoke' has it. RatioTest runs on every host.

import os
import platform
import struct
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
QEMU = Path(os.environ.get("QEMU", ROOT / "build" / "qemu-system-aarch64"))
TIMEOUT = 60

# Writes the digit of its exception level to UART10, then powers off. The
# "hello" guest does not run here: QEMU's hvf code stops at a device access
# whose instruction the processor does not describe, such as one that also
# updates its address register.
GUEST = (
    0xd5384241,     # mrs   x1, CurrentEL
    0xd342fc21,     # lsr   x1, x1, #2
    0x1100c021,     # add   w1, w1, #'0'
    0xd2820000,     # movz  x0, #0x1000
    0xf2afa000,     # movk  x0, #0x7d00, lsl #16
    0xf2c00200,     # movk  x0, #0x10, lsl #32
    0xb9000001,     # str   w1, [x0]
    0x52800100,     # movz  w0, #8
    0x72b08000,     # movk  w0, #0x8400, lsl #16
    0xd4000003,     # smc   #0              (PSCI SYSTEM_OFF)
    0x14000000,     # b     .
)

# 2^32 turns of a loop first: a second or so at full speed, well above the
# time a QEMU that holds the cores takes to time the host
COUNT = (
    0xd2c00022,     # movz  x2, #1, lsl #32
    0xf1000442,     # subs  x2, x2, #1
    0x54ffffe1,     # b.ne  . - 4
)


def hvf_supported():
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        return False
    result = subprocess.run(["sysctl", "-n", "kern.hv_support"],
                            capture_output=True, text=True)
    return result.stdout.strip() == "1"


@unittest.skipUnless(QEMU.exists(), "build QEMU first (make build)")
@unittest.skipUnless(hvf_supported(), "needs an Apple silicon Mac")
class HvfTest(unittest.TestCase):

    def boot(self, machine="raspi5b", *args, code=GUEST):
        """Run the guest and return (exit status, UART output, messages)."""
        with tempfile.NamedTemporaryFile(suffix=".bin") as guest:
            guest.write(struct.pack(f"<{len(code)}I", *code))
            guest.flush()
            result = subprocess.run(
                [str(QEMU), "-M", machine, "-accel", "hvf", "-display",
                 "none", "-monitor", "none", "-serial", "stdio", "-kernel",
                 guest.name, *args],
                stdin=subprocess.DEVNULL, capture_output=True, text=True,
                timeout=TIMEOUT)
        if "bits of physical address" in result.stderr:
            self.skipTest("the hypervisor's physical addresses are too short")
        return result.returncode, result.stdout, result.stderr

    def test_held_to_a_pi5s_speed(self):
        status, out, err = self.boot()
        self.assertEqual((status, out), (0, "1"), err)
        self.assertIn("holding them to its speed", err)

    def test_ratio_slows_the_cores(self):
        """Held to a fifth of the host's speed, a loop takes several times
        as long, though both runs count the time QEMU takes to start"""
        took = {}
        for option in ("cpu-speed=host", "cpu-speed-ratio=5"):
            start = time.monotonic()
            status, out, err = self.boot(f"raspi5b,{option}",
                                         code=COUNT + GUEST)
            took[option] = time.monotonic() - start
            self.assertEqual((status, out), (0, "1"), err)
        self.assertGreater(took["cpu-speed-ratio=5"],
                           3 * took["cpu-speed=host"], took)

    def test_host_speed(self):
        status, out, err = self.boot("raspi5b,cpu-speed=host")
        self.assertEqual((status, out, err), (0, "1", ""))

    def test_cpu_types(self):
        """The CPU is the host's: naming it works, and a Cortex-A76 is
        refused, not replaced"""
        status, out, err = self.boot("raspi5b,cpu-speed=host", "-cpu", "host")
        self.assertEqual((status, out), (0, "1"), err)
        status, _, err = self.boot("raspi5b", "-cpu", "cortex-a76")
        self.assertNotEqual(status, 0)
        self.assertIn("cortex-a76", err)

    def test_no_el3(self):
        status, _, err = self.boot("raspi5b,secure=on")
        self.assertNotEqual(status, 0)
        self.assertIn("cannot run a guest at EL3", err)


@unittest.skipUnless(QEMU.exists(), "build QEMU first (make build)")
class RatioTest(unittest.TestCase):

    def test_range(self):
        """Checked whatever the accelerator and the host"""
        for value in ("0.5", "5.5", "-1"):
            with self.subTest(value=value):
                result = subprocess.run(
                    [str(QEMU), "-M", f"raspi5b,cpu-speed-ratio={value}",
                     "-display", "none", "-S"], stdin=subprocess.DEVNULL,
                    capture_output=True, text=True, timeout=TIMEOUT)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn("must be from 1 to 5", result.stderr)

    def test_reads_0_when_nothing_is_held(self):
        """TCG runs as fast as it can, whatever the option says"""
        result = subprocess.run(
            [str(QEMU), "-M", "raspi5b,cpu-speed-ratio=3", "-accel", "tcg",
             "-display", "none", "-serial", "none", "-monitor", "stdio",
             "-S"], input="qom-get /machine cpu-speed-ratio\nquit\n",
            capture_output=True, text=True, timeout=TIMEOUT)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertRegex(result.stdout, r"\n0(\.0*)?\s")


if __name__ == "__main__":
    unittest.main()
