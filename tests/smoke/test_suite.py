# SPDX-License-Identifier: GPL-2.0-or-later
#
# Run the bare-metal test suite (tests/guest/suite) on raspi5b across core
# counts, with the machine's built-in device tree, a -dtb one and none, at
# EL2 and at EL3, and check its transcript (format: tests/guest/README.md).

import collections
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

from test_dtb import Qmp
from test_hello import QEMU, ROOT, TIMEOUT

SUITE = Path(os.environ.get("SUITE", ROOT / "tests/guest/build/suite.elf"))
DTS = Path(__file__).with_name("bcm2712-min.dts")

RESULT = re.compile(r"^(PASS|FAIL|SKIP): ([^:]+)(?:: (.*))?$")

# Every test the suite's sources declare, so that one missing from the
# build or the transcript fails the run rather than going unnoticed
TEST_DECL = re.compile(r'^TEST\(\w+,\s*"([^"]+)"\)', re.MULTILINE)
EXPECTED = {name for src in (ROOT / "tests/guest/suite").glob("*.c")
            for name in TEST_DECL.findall(src.read_text())}

# uart/echo asks for a line with this note and skips without an answer
ECHO_PROMPT = "# uart/echo: send a line"

# Tests that run a guest of EL2, which the suite at EL3 is not
GUEST_TESTS = {name for name in EXPECTED
               if name.startswith(("stage2/", "timer/guest-", "traps/",
                                   "vgic/", "vhe/"))}

# Skipped wherever the suite runs: uart/echo, unless answered
ALWAYS_SKIPPED = {"uart/echo"}


# Device trees the suite runs with: the machine's own, a -dtb blob, none
DT_MODES = ("builtin", "file", "none")

# The card in the SD card slot: 1 MiB, as QEMU's cards are a power of 2 in
# size, with a master boot record whose partitions sd/mbr lists
SD_SIZE = 1 << 20
SD_PARTITIONS = ((0x0c, 64, 960), (0x83, 1024, 1024))  # type, start, sectors


# How long a machine stays in one QEMU, in seconds, when it moves
MOVE_EVERY = 0.3


def moving(count, every=MOVE_EVERY):
    """What to put before QEMU's command line for the machine to move to a
    new QEMU every @every seconds; the file @count gets the number of
    moves"""
    return [sys.executable, str(Path(__file__).with_name("moving.py")),
            str(every), str(count)]


def replaying(mode, log):
    """QEMU's arguments to "record" a run in the file @log, or to "replay"
    it from there: QEMU does both with one core. Time counts instructions,
    64 ns each, and starts from a set date."""
    return ["-smp", "1", "-icount", f"shift=6,rr={mode},rrfile={log}",
            "-rtc", "base=2026-01-01T00:00:00,clock=vm"]


def write_sd_image(path):
    """Write the card's image, blank but for its master boot record."""
    image = bytearray(SD_SIZE)
    for i, (ptype, start, sectors) in enumerate(SD_PARTITIONS):
        entry = 446 + 16 * i
        image[entry + 4] = ptype
        image[entry + 8:entry + 16] = struct.pack("<II", start, sectors)
    image[510:512] = b"\x55\xaa"
    path.write_bytes(image)


# One boot of the suite: the results {name: (outcome, detail)} parsed from
# the transcript, the transcript itself, QEMU's exit status, and whether
# QEMU had to be killed at TIMEOUT
Run = collections.namedtuple("Run", "results out status timed_out")


def run_suite(*machine_args, dtb=None, secure=False, bios=None, answer=None,
              sd=True, moves=None, stepping="c1"):
    """Boot the suite and return its Run.

    @dtb is a -dtb blob, None for the built-in tree, or "none" for no tree.
    @secure gives the suite EL3; @bios is firmware to own EL3 instead,
    which starts the suite as the firmware would a kernel.
    @answer is the line to send when uart/echo asks for one.
    @sd puts a card, a fresh one each run, in the SD card slot.
    @moves has the machine move to a new QEMU all the time (moving.py), as
    many times as the file @moves says after.
    """
    machine = f"raspi5b,soc-stepping={stepping}"
    if secure or bios:
        machine += ",secure=on"
    if dtb == "none":
        machine += ",builtin-dtb=off"
    cmd = [str(QEMU), "-M", machine, "-display", "none", "-monitor", "none",
           "-serial", "stdio", "-kernel", str(SUITE), *machine_args]
    if dtb not in (None, "none"):
        cmd += ["-dtb", str(dtb)]
    if bios:
        cmd += ["-bios", str(bios)]
    elif secure:
        cmd += ["-semihosting-config", "enable=on,target=native"]
    with tempfile.TemporaryDirectory() as tmp:
        if sd:
            image = Path(tmp) / "sd.img"
            write_sd_image(image)
            cmd += ["-drive", f"if=sd,format=raw,file={image}"]
        if moves:
            cmd = [*moving(moves), *cmd, "-rtc", "clock=vm"]
        return run_cmd(cmd, answer)


def run_cmd(cmd, answer):
    """Run the suite's QEMU command line @cmd and return its Run."""
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.DEVNULL, text=True)
    timed_out = threading.Event()

    def kill():
        timed_out.set()
        proc.kill()

    timer = threading.Timer(TIMEOUT, kill)
    timer.start()
    lines = []
    try:
        for line in proc.stdout:
            lines.append(line)
            if answer is not None and line.startswith(ECHO_PROMPT):
                proc.stdin.write(answer + "\n")
                proc.stdin.flush()
        status = proc.wait()
    finally:
        timer.cancel()
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        proc.stdin.close()
        proc.stdout.close()
    out = "".join(lines).replace("\r\n", "\n")
    results = {}
    for line in out.splitlines():
        m = RESULT.match(line)
        if m:
            results[m.group(2)] = (m.group(1), m.group(3))
    return Run(results, out, status, timed_out.is_set())


class SuiteChecks:
    """Checks of a suite Run, for the test cases that boot the suite."""

    def assertExited(self, run):
        """QEMU ran to the guest's exit and returned 0: a transcript alone
        would also pass with the guest hung in SYSTEM_OFF, or QEMU crashing
        after the summary."""
        self.assertFalse(run.timed_out,
                         f"QEMU was killed after {TIMEOUT} s\n{run.out}")
        self.assertEqual(run.status, 0,
                         f"QEMU exited with {run.status}\n{run.out}")

    def check(self, run, skipped):
        """QEMU exited cleanly; every declared test ran, and passed except
        @skipped."""
        self.assertExited(run)
        out = run.out
        skipped = set(skipped) | ALWAYS_SKIPPED
        self.assertIn("END: PASS", out, out)
        self.assertNotIn("PANIC", out, out)
        self.assertIn(f"# {len(EXPECTED)} tests\n", out, out)
        self.assertEqual(set(run.results), EXPECTED, out)
        self.assertLessEqual(skipped, EXPECTED)
        for name, (outcome, detail) in run.results.items():
            expected = "SKIP" if name in skipped else "PASS"
            self.assertEqual(outcome, expected, f"{name}: {detail}\n{out}")


@unittest.skipUnless(QEMU.exists() and SUITE.exists(),
                     "build QEMU and the guests first (make build guest)")
@unittest.skipUnless(shutil.which("dtc"),
                     "needs dtc (device-tree-compiler)")
class SuiteTest(SuiteChecks, unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp())
        cls.addClassCleanup(shutil.rmtree, cls.tmp)
        cls.dtb = cls.tmp / "bcm2712-min.dtb"
        subprocess.run(["dtc", "-q", "-I", "dts", "-O", "dtb",
                        "-o", cls.dtb, DTS], check=True)

    def suite_dtb(self, mode):
        return {"builtin": None, "file": self.dtb, "none": "none"}[mode]

    def test_el2(self):
        for smp in (1, 2, 4):
            for mode in DT_MODES:
                with self.subTest(smp=smp, dt=mode):
                    run = run_suite("-smp", str(smp), dtb=self.suite_dtb(mode))
                    skipped = {"timer/secure-physical",
                               "gic/security-groups"}
                    if smp == 1:
                        skipped.add("psci/cpu-on-off")
                    if mode == "none":
                        skipped.add("platform/device-tree")
                    self.check(run, skipped)
                    self.assertIn(f"# EL2, {smp} cores", run.out)
                    self.assertIn(f"# smp/sgi: {smp} cores", run.out)

    def test_el3(self):
        for mode in DT_MODES:
            with self.subTest(dt=mode):
                run = run_suite(dtb=self.suite_dtb(mode), secure=True)
                skipped = {"psci/version", "psci/cpu-on-off", "smp/cpu-on",
                           "timer/el2-physical"} | GUEST_TESTS
                if mode == "none":
                    skipped.add("platform/device-tree")
                self.check(run, skipped)
                self.assertIn("# EL3, 4 cores", run.out)
                self.assertIn("# smp/sgi: 4 cores", run.out)

    def test_d0(self):
        """The suite on the D0 stepping, whose console has another
        interrupt, which the tree gives"""
        for secure in (False, True):
            with self.subTest(secure=secure):
                run = run_suite(secure=secure, stepping="d0")
                self.assertExited(run)
                self.assertIn("END: PASS", run.out, run.out)
                self.assertEqual(set(run.results), EXPECTED, run.out)

    def test_moving(self):
        """The suite passes as its machine moves from QEMU to QEMU: every
        device's state is saved and restored, in the middle of anything"""
        moves = self.tmp / "moves"
        for secure in (False, True):
            with self.subTest(secure=secure):
                run = run_suite(secure=secure, moves=moves)
                self.assertExited(run)
                self.assertIn("END: PASS", run.out, run.out)
                self.assertEqual(set(run.results), EXPECTED, run.out)
                self.assertGreater(int(moves.read_text()), 3)

    def test_snapshot(self):
        """savevm in the middle of the suite, and loadvm twice, later on:
        each time it goes on from there, and it passes in the end"""
        # At EL3, it is saved after the last reset, while the other cores
        # sleep in WFE until the smp tests' SEV
        for secure, middle in ((False, "PASS: gic/"),
                               (True, "PASS: reset/system-reset")):
            with self.subTest(secure=secure):
                self.snapshot(secure, middle)

    def snapshot(self, secure, middle):
        log, image = self.tmp / f"serial-{secure}", self.tmp / "sd.img"
        write_sd_image(image)
        log.touch()
        # Snapshots go to the overlay that snapshot=on puts on the card
        qemu = Qmp(self, "-M", f"raspi5b,secure={'on' if secure else 'off'}",
                   "-kernel", str(SUITE), "-rtc", "clock=vm",
                   "-semihosting-config", "enable=on,target=native", "-drive",
                   f"if=sd,format=raw,file={image},snapshot=on",
                   serial=f"file:{log}")

        def wait(text, count):
            deadline = time.monotonic() + TIMEOUT
            while log.read_text().count(text) < count:
                self.assertLess(time.monotonic(), deadline, log.read_text())
                time.sleep(0.01)

        def monitor(command):
            self.assertEqual(
                qemu.execute("human-monitor-command",
                             **{"command-line": command}), "")

        wait(middle, 1)
        monitor("savevm middle")
        for count in (1, 2):
            wait("PASS: timer/el1-physical", count)
            monitor("loadvm middle")
        self.assertEqual(qemu.proc.wait(TIMEOUT), 0)
        out = log.read_text().replace("\r\n", "\n")
        self.assertEqual(out.count("PASS: timer/el1-physical\n"), 3, out)
        self.assertIn("END: PASS", out, out)
        self.assertNotIn("FAIL:", out, out)

    def test_replay(self):
        """A recorded run replays bit for bit: the output, with its times,
        addresses and random numbers, is the same"""
        image = self.tmp / "replay.img"
        for secure in (False, True):
            with self.subTest(secure=secure):
                machine = "raspi5b,secure=on" if secure else "raspi5b"
                runs = []
                for mode in ("record", "replay"):
                    # The card's reads and writes are synchronous, so it
                    # needs no blkreplay driver (it hangs with one)
                    write_sd_image(image)
                    runs.append(run_cmd(
                        [str(QEMU), "-M", machine, "-display", "none",
                         "-serial", "stdio", "-monitor", "none",
                         "-kernel", str(SUITE), "-nic", "none",
                         "-semihosting-config", "enable=on,target=native",
                         "-drive", f"if=sd,format=raw,file={image}",
                         *replaying(mode, self.tmp / "replay.log")], None))
                for run in runs:
                    self.assertExited(run)
                    self.assertIn("END: PASS", run.out, run.out)
                    self.assertEqual(set(run.results), EXPECTED, run.out)
                self.assertEqual(runs[0].out, runs[1].out)

    def test_lead(self):
        """With -icount lead, the guest's times are the same on every run:
        how late the host is does not show"""
        runs = [run_suite("-icount", "shift=6,sleep=on,lead=10000000",
                          "-rtc", "base=2026-01-01T00:00:00,clock=vm",
                          "-seed", "1", "-nic", "none") for _ in range(2)]
        for run in runs:
            self.assertExited(run)
            self.assertIn("END: PASS", run.out, run.out)
            self.assertEqual(set(run.results), EXPECTED, run.out)
        # The machine resets itself some times before this measurement, and
        # a reset waits for the host: the rest does not depend on when it was
        first, second = ([line for line in run.out.splitlines()
                          if not line.startswith("# systimer/rate:")]
                         for run in runs)
        self.assertEqual(first, second)

    def test_lead_refused(self):
        for options in ("shift=0,sleep=off,lead=1000", "shift=auto,lead=1000",
                        "shift=0,lead=2000000000"):
            with self.subTest(options=options):
                proc = subprocess.run([str(QEMU), "-M", "raspi5b", "-display",
                                       "none", "-icount", options],
                                      capture_output=True, text=True,
                                      timeout=TIMEOUT, check=False)
                self.assertEqual(proc.returncode, 1)
                self.assertIn("icount: lead is up to a second", proc.stderr)

    def test_dt_addresses_used(self):
        """Every device the runtime uses is found in both trees."""
        for mode in ("builtin", "file"):
            with self.subTest(dt=mode):
                run = run_suite(dtb=self.suite_dtb(mode))
                self.assertExited(run)
                self.assertIn("uart 0x107d001000 (dt), gic 0x107fff9000/"
                              "0x107fffa000 (dt), systimer 0x107c003000 "
                              "intid 96-99 (dt)", run.out)
                self.assertIn("# pm 0x107d200000 (dt)", run.out)
                self.assertIn("mbox 0x107c013880 (dt)", run.out)
                self.assertIn("rng 0x107d208000 (dt)", run.out)

    def test_no_dt_uses_defaults(self):
        run = run_suite(dtb="none")
        self.assertExited(run)
        self.assertIn("no device tree", run.out)
        self.assertIn("uart 0x107d001000 (default)", run.out)
        self.assertIn("# pm 0x107d200000 (default)", run.out)

    def test_sd_card(self):
        """sd/mbr finds SDIO1 in both trees, and without one, and lists
        the partitions of the card in its slot."""
        for mode in DT_MODES:
            with self.subTest(dt=mode):
                run = run_suite(dtb=self.suite_dtb(mode))
                self.assertExited(run)
                self.assertEqual(run.results.get("sd/mbr"), ("PASS", None),
                                 run.out)
                source = "default" if mode == "none" else "dt"
                self.assertIn(f"# sd/mbr: host 0x1000fff000 ({source}), "
                              "SDSC card", run.out)
                for i, (ptype, start, sectors) in enumerate(SD_PARTITIONS):
                    self.assertIn(f"# sd/mbr: partition {i + 1}: type "
                                  f"0x{ptype:02x}, {sectors} sectors from "
                                  f"{start}\n", run.out)

    def test_sd_no_card(self):
        """sd/mbr skips with the slot empty, as it is by default."""
        run = run_suite(sd=False)
        self.check(run, {"timer/secure-physical", "gic/security-groups",
                         "sd/mbr"})
        self.assertEqual(run.results["sd/mbr"],
                         ("SKIP", "no card in the slot"), run.out)

    def test_temperature(self):
        """avs/temperature finds the AVS monitor and its thermal zone in
        both trees, and without one, and reads the temperature -global
        sets, as the firmware reports it."""
        for mode in DT_MODES:
            with self.subTest(dt=mode):
                run = run_suite("-global",
                                "bcm2711-avs-monitor.temperature=65000",
                                dtb=self.suite_dtb(mode))
                self.assertExited(run)
                self.assertEqual(run.results.get("avs/temperature"),
                                 ("PASS", None), run.out)
                source = "default" if mode == "none" else "dt"
                self.assertIn("# avs/temperature: monitor 0x107d542000 "
                              f"({source}), code 700, 65000 millidegrees C, "
                              "firmware 65000\n", run.out)

    def test_uart_echo(self):
        """The suite receives the line it asks for over UART10."""
        line = "raspi5b uart/echo 0123456789"
        run = run_suite(answer=line)
        self.assertExited(run)
        self.assertEqual(run.results.get("uart/echo"), ("PASS", None), run.out)
        self.assertIn(f'# uart/echo: received "{line}"', run.out)

    def test_probe(self):
        """The identification registers are dumped, sorted by name."""
        run = run_suite()
        self.assertExited(run)
        names = [line.split("=")[0] for line in run.out.splitlines()
                 if line.startswith("# probe: ")]
        self.assertGreater(len(names), 10, run.out)
        self.assertEqual(names, sorted(names))
        self.assertIn("# probe: midr_el1=0x414fd0b1", run.out)

    def test_resets(self):
        """The resetting tests really reset the machine, and only once each
        time they ask: twice for mbox/tryboot (into a tryboot and out of
        it), once for pm/watchdog-reset, four times (three PSCI
        SYSTEM_RESETs, then the watchdog) for reset/system-reset."""
        for secure in (False, True):
            with self.subTest(secure=secure):
                run = run_suite(secure=secure)
                self.assertExited(run)
                out = run.out
                self.assertIn("# pm 0x107d200000 (dt), boot 1, reset "
                              "status 0x1000", out)
                for boot in (2, 3):
                    self.assertIn(f"# boot {boot}: mbox/tryboot reset", out)
                self.assertIn("# boot 4: pm/watchdog-reset reset", out)
                for boot in range(5, 9):
                    self.assertIn(f"# boot {boot}: reset/system-reset "
                                  "reset", out)
                self.assertNotIn("boot 9", out)
                for name in ("mbox/tryboot", "pm/watchdog-reset",
                             "reset/system-reset"):
                    self.assertEqual(out.count(f"PASS: {name}\n"), 1, out)

if __name__ == "__main__":
    unittest.main()
