# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Jaume Puig
#
# scripts/rpi5-lab, which runs programs on a simulated Pi: how it reads
# scenarios, what it asks of QEMU, what it refuses, and the order of a test,
# on a machine that is only pretended. The examples must be scenarios it
# reads, of instruments QEMU has.

import importlib.machinery
import importlib.util
import io
import json
import os
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr
from pathlib import Path
from unittest import mock

from test_hello import QEMU, ROOT, TIMEOUT

SCRIPT = ROOT / "scripts" / "rpi5-lab"
EXAMPLES = sorted((ROOT / "examples").glob("*.toml"))


def load_script():
    """scripts/rpi5-lab as a module, leaving no bytecode beside it"""
    loader = importlib.machinery.SourceFileLoader("rpi5_lab", str(SCRIPT))
    spec = importlib.util.spec_from_loader("rpi5_lab", loader)
    module = importlib.util.module_from_spec(spec)
    with mock.patch.object(sys, "dont_write_bytecode", True):
        loader.exec_module(module)
    return module


lab = load_script()


class FakeProcess:
    """An ssh that ends when the test's clock gets to @end"""

    def __init__(self, clock, end, code):
        self.clock, self.end, self.returncode = clock, end, None
        self.code = code

    def poll(self):
        if self.clock.now >= self.end:
            self.returncode = self.code
        return self.returncode

    def terminate(self):
        pass

    def kill(self):
        self.returncode = -9

    def wait(self):
        return self.returncode


class FakePi:
    """A machine whose time goes on by 10 ms each time it is asked for it,
    and that notes what is done to it"""

    path = Path("/pi")

    def __init__(self, command_takes=2.0, code=0):
        self.now = 100.0
        self.done = []
        self.command_takes, self.code = command_takes, code

    def guest_time(self):
        self.now += 0.01
        return self.now

    def ssh(self, command, **_options):
        self.done.append(("ssh", command))
        return FakeProcess(self, self.now + self.command_takes, self.code)

    def set(self, name, value):
        self.done.append(("set", name, value))

    def link(self, up):
        self.done.append(("link", up))


class ScenarioCase(unittest.TestCase):

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)

    def write(self, text):
        path = self.tmp / "scenario.toml"
        path.write_text(text)
        return path

    def make(self, text, pi):
        results = self.tmp / "results"
        results.mkdir()
        return lab.Test(pi, self.write(text), results, {})


class ReadTest(ScenarioCase):

    def refused(self, text, why):
        with self.assertRaisesRegex(lab.LabError, why):
            lab.read_scenario(self.write(text))

    def test_examples(self):
        self.assertTrue(EXAMPLES)
        for path in EXAMPLES:
            with self.subTest(path.name):
                scenario = lab.read_scenario(path)
                for local in scenario.get("push", {}):
                    self.assertTrue((path.parent / local).exists(), local)

    def test_unknown(self):
        run = '[run]\ncommand = "true"\n'
        self.refused(run + "[machine]\nmood = 1\n", "what is mood")
        self.refused(run + "[machines]\nmode = 1\n", r"what is \[machines\]")
        self.refused(run + "[[event]]\nat = 1\nlinks = 1\n", "what is links")
        self.refused(run + '[[event]]\nlink = "up"\n', "an event has no at")
        self.refused("[machine]\n", "no command")
        self.refused("[run\n", "scenario.toml")

    def test_devices(self):
        """What a [[device]] becomes on QEMU's command line"""
        out = Path("/out")
        self.assertEqual(
            lab.device_option(0, {"type": "ptp-master", "id": "gm",
                                  "one-step": True, "enabled": False,
                                  "error-ppt": -5}, out, 1),
            "ptp-master,id=gm,one-step=on,enabled=off,error-ppt=-5,"
            "netdev=cable")
        self.assertEqual(
            lab.device_option(3, {"type": "pin-recorder",
                                  "pins": "GPIO5:GPIO6"}, out, 1),
            "pin-recorder,pins=GPIO5:GPIO6,id=pin-recorder-3,"
            "file=/out/pins.txt")
        # A machine switched on again does not write over what it recorded;
        # a comma in a value is two for QEMU
        self.assertEqual(
            lab.device_option(1, {"type": "ptp-recorder", "netdev": "x",
                                  "file": "a,b.txt"}, out, 2),
            "ptp-recorder,netdev=x,file=/out/a,,b-2.txt,id=ptp-recorder-1")
        with self.assertRaisesRegex(lab.LabError, "no type"):
            lab.device_option(0, {}, out, 1)


class PlayTest(ScenarioCase):

    def play(self, text, pi):
        test = self.make(text, pi)
        with redirect_stderr(io.StringIO()), mock.patch.object(lab.time,
                                                               "sleep"):
            return test.play(), test

    def test_events(self):
        """Events happen in the order of their times, by the guest's clock,
        and the command's exit code is the test's"""
        pi = FakePi(code=7)
        code, test = self.play("""
            [run]
            command = "work"
            [[event]]
            at = 1.5
            link = "down"
            [[event]]
            at = 0.5
            set = "gps.enabled"
            value = false
            [[event]]
            at = 1.6
            load = { cpu = 2, seconds = 3 }
            """, pi)
        self.assertEqual(code, 7)
        self.assertEqual(pi.done, [
            ("ssh", "work"), ("set", "gps.enabled", False), ("link", False),
            ("ssh", "stress-ng --quiet --timeout 3s --cpu 2")])
        for event in test.events:
            self.assertGreaterEqual(event["happened"], event["at"])
            self.assertLess(event["happened"], event["at"] + 0.05)

    def test_ends_with_command(self):
        """What was to happen after the command's end does not"""
        pi = FakePi(command_takes=0.5)
        code, _ = self.play("""
            [run]
            command = "work"
            [[event]]
            at = 1
            link = "down"
            """, pi)
        self.assertEqual(code, 0)
        self.assertEqual(pi.done, [("ssh", "work")])

    def test_timeout(self):
        code, _ = self.play("""
            [run]
            command = "work"
            timeout = 0
            """, FakePi(command_takes=1e9))
        self.assertEqual(code, 124)

    def test_wrong_events(self):
        for event in ('link = "sideways"', 'power = "on"',
                      'load = { heat = 1 }'):
            with self.subTest(event), self.assertRaises(lab.LabError):
                test = lab.Test(FakePi(), self.write(
                    f'[run]\ncommand = "x"\n[[event]]\nat = 0\n{event}\n'),
                    self.tmp, {})
                test.happen(test.scenario["event"][0])


class CommandLineTest(unittest.TestCase):

    def arguments(self, *argv):
        args = lab.parser().parse_args(["start", "dir", *argv])
        args.qemu_args = []
        return args

    def test_modes(self):
        exact = lab.qemu_arguments(self.arguments(), 1, None)
        self.assertIn("shift=0,sleep=on,lead=10000000", exact)
        self.assertNotIn("-accel", exact)
        fast = lab.qemu_arguments(self.arguments("--mode", "fast"), 1, "kvm")
        self.assertNotIn("-icount", fast)
        self.assertEqual(fast[fast.index("-accel") + 1], "kvm")

    def test_cable(self):
        self.assertEqual(lab.cable_netdev("none"), "hubport,hubid=1,id=cable")
        self.assertEqual(lab.cable_netdev("host"), "user,id=cable")
        self.assertEqual(lab.cable_netdev("dgram,remote.type=unix"),
                         "dgram,id=cable,remote.type=unix")
        self.assertIn("nic,netdev=cable",
                      lab.qemu_arguments(self.arguments(), 1, None))
        self.assertIn("nic,netdev=cable,macaddr=02:00:00:00:00:01",
                      lab.qemu_arguments(self.arguments(
                          "--mac", "02:00:00:00:00:01"), 1, None))

    def test_property(self):
        path = lab.Pi.property_path
        self.assertEqual(path("gps.sent"),
                         ("/machine/peripheral/gps", "sent"))
        self.assertEqual(path("/machine/phy.clock-time"),
                         ("/machine/phy", "clock-time"))
        with self.assertRaises(lab.LabError):
            path("gps")

    def test_refusals(self):
        """Exit code 125 is of the tool's own errors, not of a command's"""
        with tempfile.TemporaryDirectory() as tmp:
            for argv, why in (
                    (["start"], "has no Pi"), (["run", "true"], "has no Pi")):
                proc = subprocess.run([sys.executable, str(SCRIPT), argv[0],
                                       tmp, *argv[1:]], capture_output=True,
                                      text=True, check=False)
                self.assertEqual(proc.returncode, 125, proc.stderr)
                self.assertIn(why, proc.stderr)
            Path(tmp, "card.img").touch()
            for argv, why in (
                    (["run", tmp, "true"], "is off"),
                    (["stop", tmp], "is off"),
                    (["start", tmp, "--speed", "fp"],
                     "--speed needs --mode fast")):
                proc = subprocess.run([sys.executable, str(SCRIPT), *argv],
                                      capture_output=True, text=True,
                                      check=False)
                self.assertEqual(proc.returncode, 125, proc.stderr)
                self.assertIn(why, proc.stderr)


@unittest.skipUnless(QEMU.exists(), "build QEMU first (make build)")
class InstrumentTest(ScenarioCase):

    def test_examples(self):
        """QEMU has the instruments of the examples, their properties and
        the ones the events set"""
        for path in EXAMPLES:
            with self.subTest(path.name):
                scenario = lab.read_scenario(path)
                devices = [option for number, device in
                           enumerate(scenario.get("device", []))
                           for option in ("-device", lab.device_option(
                               number, device, self.tmp, 1))]
                commands = [{"execute": "qmp_capabilities"}]
                for event in scenario.get("event", []):
                    if "set" in event:
                        ident, name = lab.Pi.property_path(event["set"])
                        commands.append({"execute": "qom-set", "arguments": {
                            "path": ident, "property": name,
                            "value": event["value"]}})
                commands.append({"execute": "quit"})
                proc = subprocess.run(
                    [str(QEMU), "-M", "raspi-cm5", "-m", "1G", "-S",
                     "-display", "none", "-qmp", "stdio",
                     "-netdev", lab.cable_netdev("none"),
                     "-net", "nic,netdev=cable", *devices],
                    input="\n".join(map(json.dumps, commands)), text=True,
                    capture_output=True, timeout=TIMEOUT, check=False,
                    env=dict(os.environ))
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertEqual(proc.stdout.count('"return"'),
                                 len(commands), proc.stdout)


if __name__ == "__main__":
    unittest.main()
