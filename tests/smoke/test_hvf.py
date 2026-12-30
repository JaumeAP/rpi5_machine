# SPDX-License-Identifier: GPL-2.0-or-later
#
# The machine on a Mac's own cores (-accel hvf). CI has no Mac, so this runs
# by hand on one with Apple silicon, as part of 'make check-smoke'.

import os
import platform
import struct
import subprocess
import tempfile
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


def hvf_supported():
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        return False
    result = subprocess.run(["sysctl", "-n", "kern.hv_support"],
                            capture_output=True, text=True)
    return result.stdout.strip() == "1"


@unittest.skipUnless(QEMU.exists(), "build QEMU first (make build)")
@unittest.skipUnless(hvf_supported(), "needs an Apple silicon Mac")
class HvfTest(unittest.TestCase):

    def boot(self, machine="raspi5b", *args):
        """Run the guest and return (exit status, UART output, messages)."""
        with tempfile.NamedTemporaryFile(suffix=".bin") as guest:
            guest.write(struct.pack(f"<{len(GUEST)}I", *GUEST))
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
        self.assertIn("a Raspberry Pi 5's", err)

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


if __name__ == "__main__":
    unittest.main()
