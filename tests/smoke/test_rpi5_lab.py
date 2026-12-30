# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Jaume Puig
#
# scripts/rpi5-lab, which runs programs on a simulated Pi: how it reads
# scenarios, what it asks of QEMU, what it refuses, and the order of a test,
# on a machine that is only pretended; how it switches a machine on and off,
# with a process in place of QEMU's; and its exit codes. The examples must be
# scenarios it reads, of instruments QEMU has.

import importlib.machinery
import importlib.util
import io
import json
import os
import subprocess
import sys
import tempfile
import time
import unittest
from contextlib import redirect_stderr
from pathlib import Path
from unittest import mock

from test_hello import QEMU, ROOT, TIMEOUT
from test_rpi5_boot import HAVE_MTOOLS, make_card, read_card_file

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
    """An ssh that ends when the test's clock gets to @end, or, with ssh's
    own 255, when the machine goes off"""

    def __init__(self, clock, end, code):
        self.clock, self.end, self.returncode = clock, end, None
        self.code = code
        self.boot = clock.boots

    def poll(self):
        if self.returncode is None:
            self.clock.now += 0.001
            if self.clock.now >= self.end:
                self.returncode = self.code
            elif self.clock.state is None or self.clock.boots != self.boot:
                self.returncode = 255
        return self.returncode

    def terminate(self):
        pass

    def kill(self):
        self.returncode = -9

    def wait(self, timeout=None):
        if self.poll() is None and timeout is not None:
            raise subprocess.TimeoutExpired("ssh", timeout)
        return self.returncode


class FakePi:
    """A machine whose time goes on by 10 ms each time it is asked for it,
    and that notes what is done to it. @shells has the exit codes of the
    commands that shell() is to fail, @missing the files that are not there."""

    path = Path("/pi")

    def __init__(self, command_takes=2.0, code=0, shells=(), missing=()):
        self.now = 100.0
        self.done = []
        self.command_takes, self.code = command_takes, code
        self.shells, self.missing = dict(shells), missing
        self.state = {"pid": 1}
        self.boots = 0
        self.host = 0.0

    def host_time(self):
        self.host += 0.001
        return self.host

    need_answer = lab.Pi.need_answer

    def need_on(self):
        if self.state is None:
            raise lab.LabError("the Pi is off")

    def guest_time(self):
        self.now += 0.01
        return self.now

    def ssh(self, command, group=None, **_options):
        self.done.append(("ssh", command))
        return FakeProcess(self, self.now + self.command_takes, self.code)

    def end(self, group):
        self.done.append(("end",))

    def shell(self, command, timeout=None, group=None, **_options):
        self.done.append(("shell", command))
        if self.state is None:
            return 255, None
        return self.shells.get(command, 0), None

    def copy(self, sources, dest):
        self.done.append(("copy", *sources, dest))
        if any(name in source for name in self.missing
               for source in sources):
            raise lab.LabError(f"cannot copy {' '.join(sources)}")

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
        return lab.Test(pi, lab.read_scenario(self.write(text)), results)


def table(kind, text):
    return f'[run]\ncommand = "x"\n[[{kind}]]\n{text}\n'


class ReadTest(ScenarioCase):

    def refused(self, text, why):
        with self.assertRaisesRegex(lab.LabError, why):
            lab.read_scenario(self.write(text))

    def test_examples(self):
        self.assertTrue(EXAMPLES)
        for path in EXAMPLES:
            with self.subTest(path.name):
                scenario = lab.read_scenario(path)
                for local in scenario.table.get("push", {}):
                    self.assertTrue((path.parent / local).exists(), local)

    def test_unknown(self):
        run = '[run]\ncommand = "true"\n'
        self.refused(run + "[machine]\nmood = 1\n", "what is mood")
        self.refused(run + "[machines]\nmode = 1\n", r"what is \[machines\]")
        self.refused(run + "[[event]]\nat = 1\nlinks = 1\n", "what is links")
        self.refused(run + '[[event]]\nlink = "up"\n', "an event has no at")
        self.refused("[machine]\n", "no command")
        self.refused("[run\n", "scenario.toml")

    def test_wrong_events(self):
        """An event that cannot happen is refused before the machine is
        switched on, not when it is due"""
        for event, why in (
                ('link = "sideways"', "up or down"),
                ('power = "on"', "cut"),
                ('power = "cut"\noff = "long"', "off"),
                ("load = { heat = 1 }", "no heat"),
                ("load = 4", "load"),
                ('set = "gps.enabled"', "value"),
                ('set = "gps"\nvalue = 1', "ID.PROPERTY"),
                ('command = "x"\nvalue = 1', "value"),
                ("command = 1", "command"),
                ('speed = "quick"', "quick"), ("speed = 0.01", "0.05"),
                ('link = "up"\ncommand = "x"', "one"),
                ("", "one")):
            with self.subTest(event):
                self.refused(table("event", f"at = 0\n{event}"), why)
        self.refused(table("event", 'at = "soon"\nlink = "up"'), "at")

    def test_wrong_values(self):
        """So is an option of the machine that "start" would refuse"""
        for line, why in (('mode = "slow"', "mode"), ('shift = "x"', "shift"),
                          ('board = "pi4"', "board"),
                          ("qemu_args = 1", "qemu_args"),
                          ("speed = 0.01", "0.05"), ("speed = 1.1", "0.05"),
                          ("period = 50", "period"),
                          ('speed = "fp"', "fast"), ("mac = 1", "mac")):
            with self.subTest(line):
                self.refused('[run]\ncommand = "x"\n[machine]\n' + line, why)
        self.refused("[run]\ncommand = 1\n", "command")
        self.refused('[run]\ncommand = "x"\nsetup = "y"\n', "setup")

    def test_machine(self):
        """What a full [machine] and [network] ask of start(), as its
        options would. A value may look like an option."""
        test = self.make("""
            [machine]
            mode = "fast"
            board = "pi5"
            memory = "2G"
            speed = 0.4
            period = 100
            shift = 1
            append = "-x y"
            qemu_args = ["-seed", "1"]
            boot_timeout = 5
            [network]
            eth0 = "host"
            mac = "02:00:00:00:00:01"
            [run]
            command = "x"
            [[device]]
            type = "pin-wire"
            from = "GPIO1"
            """, FakePi())
        options = test.arguments()
        self.assertEqual(
            [getattr(options, name) for name in
             ("mode", "board", "memory", "speed", "period", "shift", "append",
              "qemu_args", "boot_timeout", "network", "mac", "device")],
            ["fast", "pi5", "2G", "0.4", 100, 1, "-x y", ["-seed", "1"], 5,
             "host", "02:00:00:00:00:01",
             ["pin-wire,from=GPIO1,id=pin-wire-0"]])

    def test_recorders(self):
        """Two recorders of one type do not share a file"""
        text = """
            [run]
            command = "x"
            [[device]]
            type = "ptp-recorder"
            id = "outside"
            [[device]]
            type = "pin-recorder"
            [[device]]
            type = "ptp-recorder"
            """
        test = self.make(text, FakePi())
        files = [option.rpartition("file=")[2].partition(",")[0]
                 for option in test.arguments().device]
        self.assertEqual([Path(file).name for file in files],
                         ["outside.txt", "pins.txt", "ptp-recorder-2.txt"])
        for file in 'file = "pins.txt"', 'file = "./pins.txt"':
            with self.subTest(file):
                self.refused(f"""
                    [run]
                    command = "x"
                    [[device]]
                    type = "ptp-recorder"
                    {file}
                    [[device]]
                    type = "pin-recorder"
                    """, "pins.txt")

    def test_missing_push(self):
        self.refused('[run]\ncommand = "x"\n[push]\n"nothing-here" = "."\n',
                     "nothing-here")

    def test_no_type(self):
        self.refused(table("device", 'id = "x"'), "no type")

    def test_devices(self):
        """What a [[device]] becomes on QEMU's command line"""
        out = Path("/out")
        self.assertEqual(
            lab.device_options([
                {"type": "ptp-master", "id": "gm", "one-step": True,
                 "enabled": False, "error-ppt": -5},
                {"type": "pin-recorder", "pins": "GPIO5:GPIO6"}], out),
            ["ptp-master,id=gm,one-step=on,enabled=off,error-ppt=-5,"
             "netdev=cable",
             "pin-recorder,pins=GPIO5:GPIO6,id=pin-recorder-1,"
             "file=/out/pins.txt"])
        # A machine switched on again does not write over what it recorded;
        # a comma in a value is two for QEMU
        self.assertEqual(
            lab.device_options([{"type": "ptp-recorder", "netdev": "x",
                                 "file": "a,b.txt"}], out, 2),
            ["ptp-recorder,netdev=x,file=/out/a,,b-2.txt,id=ptp-recorder-0"])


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
        code, test = self.play("""
            [run]
            command = "work"
            [[event]]
            at = 1
            link = "down"
            """, pi)
        self.assertEqual(code, 0)
        self.assertEqual(pi.done, [("ssh", "work")])
        self.assertIn("link", test.errors[0])

    def test_timeout(self):
        code, _ = self.play("""
            [run]
            command = "work"
            timeout = 0
            """, FakePi(command_takes=1e9))
        self.assertEqual(code, 124)


class RunTest(ScenarioCase):
    """A whole test: what is done to the machine, in which order, its exit
    code and its result.json"""

    COLLECT = [("shell", command) for command in lab.COLLECT.values()]

    def run_test(self, text, pi, boot=None, stops=True, speeds=(),
                 last_words=""):
        """The exit code of the scenario @text, or the error it ended in;
        @boot is what its first boot raises, @speeds what the speed limit's
        library says each time, @last_words what QEMU does when it ends"""
        pi.path = self.tmp / "pi"
        pi.path.mkdir()
        (pi.path / "console.log").write_text(
            "pin-recorder: cannot write to old: the recording ends there\n")
        pi.state = None
        speeds = iter(speeds)

        def measure(_pi):
            pi.done.append(("measure",))
            return next(speeds)

        def start(_pi, options, *_args):
            pi.done.append(("start", options.mode))
            pi.boots += 1
            pi.host += 100
            pi.state = {"pid": 1, "mode": options.mode, "accel": "hvf",
                        "speed": options.speed}
            if boot is not None:
                raise boot

        def off(how):
            def switch(_pi, *_args):
                pi.done.append((how,))
                if how == "stop" and not stops:
                    raise lab.LabError("it did not power off")
                pi.state = None
                with open(pi.path / "console.log", "a") as console:
                    console.write(last_words)
            return switch

        test = self.make(text, pi)
        with redirect_stderr(io.StringIO()) as self.log, \
             mock.patch.multiple(lab, start=start, stop=off("stop"),
                                 kill=off("kill"), measure_speed=measure), \
             mock.patch.object(lab.time, "sleep"), \
             mock.patch.object(lab.time, "monotonic", pi.host_time):
            try:
                ended = test.run()
            except (lab.LabError, KeyboardInterrupt) as err:
                ended = err
        self.assertIsNone(pi.state, "the machine was left on")
        self.result = json.loads(
            (self.tmp / "results" / "result.json").read_text())
        return ended

    def test_order(self):
        (self.tmp / "program").touch()
        pi = FakePi(code=3)
        code = self.run_test("""
            [push]
            program = "bin"
            [run]
            setup = ["one", "two"]
            command = "work"
            [collect]
            files = ["out.wav"]
            [collect.commands]
            "x.txt" = "look"
            """, pi)
        self.assertEqual(code, 3)
        self.assertEqual(self.result["exit_code"], 3)
        self.assertEqual(self.result["errors"], [])
        self.assertEqual(pi.done, [
            ("start", "exact"),
            ("copy", str(self.tmp.resolve() / "program"), "pi@127.0.0.1:bin"),
            ("shell", "one"), ("shell", "two"), ("ssh", "work"),
            *self.COLLECT, ("shell", "look"),
            ("copy", "pi@127.0.0.1:out.wav", str(self.tmp / "results")),
            ("stop",)])

    def test_first_boot_fails(self):
        for boot in (lab.LabError("no answer"), KeyboardInterrupt()):
            with self.subTest(repr(boot)):
                pi = FakePi()
                self.assertIs(self.run_test('[run]\ncommand = "work"\n', pi,
                                            boot), boot)
                self.assertEqual(pi.done, [("start", "exact"), ("kill",)])
                self.assertIsNone(self.result["exit_code"])
                self.assertIn(str(boot) or "KeyboardInterrupt",
                              self.result["errors"][0])
            self.doCleanups()
            self.setUp()

    def test_setup_fails(self):
        pi = FakePi(shells={"one": 1})
        ended = self.run_test(
            '[run]\nsetup = ["one", "two"]\ncommand = "work"\n', pi)
        self.assertRegex(str(ended), "exit code 1: one")
        self.assertEqual(pi.done, [("start", "exact"), ("shell", "one"),
                                   ("kill",)])
        self.assertEqual(self.result["errors"], ["exit code 1: one"])

    def test_missing_file(self):
        """A program that failed may have left no file: that hides neither
        its exit code nor the other files, and the machine is shut down"""
        pi = FakePi(code=3, missing=["out.wav"])
        code = self.run_test("""
            [run]
            command = "work"
            [collect]
            files = ["out.wav", "log"]
            """, pi)
        self.assertEqual(code, 3)
        self.assertEqual(pi.done[-2:], [
            ("copy", "pi@127.0.0.1:log", str(self.tmp / "results")),
            ("stop",)])
        self.assertEqual(self.result["errors"],
                         ["cannot copy pi@127.0.0.1:out.wav"])
        self.assertIn("out.wav", self.log.getvalue())

    def test_does_not_stop(self):
        pi = FakePi(code=3)
        self.assertEqual(self.run_test('[run]\ncommand = "work"\n', pi,
                                       stops=False), 3)
        self.assertEqual(pi.done[-2:], [("stop",), ("kill",)])
        self.assertEqual(self.result["errors"], ["it did not power off"])

    CUT = """
        [run]
        command = "work"
        again_after_power_cut = {}
        timeout = 150
        [[device]]
        type = "pin-recorder"
        [[event]]
        at = 0.5
        power = "cut"
        """

    def test_power_cut(self):
        """The command that begins again is the one whose exit code counts"""
        pi = FakePi(code=7)
        self.assertEqual(self.run_test(self.CUT.format("true"), pi), 7)
        self.assertEqual(pi.done, [
            ("start", "exact"), ("ssh", "work"), ("kill",),
            ("start", "exact"), ("ssh", "work"), *self.COLLECT, ("stop",)])
        self.assertEqual(self.result["ended"], "exit")

    def test_power_cut_ends_it(self):
        """The 255 of an ssh whose machine went off is no program's"""
        pi = FakePi(code=7)
        self.assertEqual(self.run_test(self.CUT.format("false"), pi), 123)
        self.assertEqual(self.result["ended"], "power cut")
        self.assertIsNone(self.result["exit_code"])

    def test_power_cut_near_timeout(self):
        """The time to boot again is no reason to say it timed out"""
        for again, code in ("false", 123), ("true", 7):
            with self.subTest(again=again):
                pi = FakePi(code=7)
                text = self.CUT.format(again).replace("150", "50")
                self.assertEqual(self.run_test(text, pi), code)
                self.assertNotIn(("end",), pi.done)
            self.doCleanups()
            self.setUp()

    def test_events_after_power_cut(self):
        """Nor is it a part of the time until an event"""
        self.run_test(self.CUT.format("true") + """
            [[event]]
            at = 1
            link = "down"
            """, FakePi())
        cut, link = self.result["events"]
        self.assertLess(cut["happened"], 0.6)
        self.assertGreaterEqual(link["happened"], 1)
        self.assertLess(link["happened"], 1.1)

    def test_no_power_cut(self):
        """One that was to come and did not makes no pass"""
        text = self.CUT.format("true").replace("0.5", "60") \
            .replace("150", "5")
        self.assertEqual(self.run_test(text, FakePi(command_takes=0.2)), 124)
        self.assertEqual(self.result["ended"], "exit")
        self.assertEqual(self.result["events"], [])
        self.assertRegex(self.result["errors"][0], "not happen.*power")

    def test_machine_ends(self):
        """The 255 of an ssh is a program's only if the machine is there"""
        pi = FakePi(code=255)
        self.assertEqual(self.run_test('[run]\ncommand = "work"\n', pi), 255)
        self.assertEqual(self.result["ended"], "exit")
        self.doCleanups()
        self.setUp()
        pi = FakePi(code=255, shells={"true": 255})
        ended = self.run_test('[run]\ncommand = "work"\n', pi)
        self.assertRegex(str(ended), "does not answer")
        self.assertIsNone(self.result["ended"])
        self.assertIsNone(self.result["exit_code"])

    def test_power_cut_after_end(self):
        pi = FakePi(code=7, command_takes=0.2)
        self.assertEqual(self.run_test(self.CUT.format("false"), pi), 7)
        self.assertEqual(self.result["ended"], "exit")

    def test_power_cut_as_it_ends(self):
        """It is not cut if it ended while the speed was asked for"""
        def measure():
            yield self.HELD
            pi.now += 10
            yield self.HELD
            yield from [self.HELD] * 9
        pi = FakePi(code=7)
        self.assertEqual(self.run_test(
            '[machine]\nmode = "fast"\nspeed = 0.3\n' +
            self.CUT.format("false"), pi, speeds=measure()), 7)
        self.assertEqual(self.result["ended"], "exit")

    def test_timeout(self):
        """It is the program in the guest that ends, not only its ssh"""
        pi = FakePi(command_takes=1e9)
        code = self.run_test('[run]\ncommand = "work"\ntimeout = 0\n', pi)
        self.assertEqual(code, 124)
        self.assertEqual(pi.done[:3], [("start", "exact"), ("ssh", "work"),
                                       ("end",)])
        self.assertEqual(self.result["ended"], "timeout")

    def test_recorder_fails(self):
        """Also when it does as QEMU ends"""
        self.assertEqual(self.run_test(
            '[run]\ncommand = "work"\n', FakePi(), last_words="bye\nqemu: "
            "ptp-recorder: cannot write to ptp.txt: No space left on device: "
            "the recording ends there\n"), 0)
        self.assertEqual(len(self.result["errors"]), 1)
        self.assertIn("ptp.txt", self.result["errors"][0])

    LIMITED = """
        [machine]
        mode = "fast"
        speed = "fp"
        [run]
        setup = ["one"]
        command = "work"
        """
    HELD = {"speed": 100.0, "share": 0.322, "too_slow_percent": 0.1,
            "stalled_percent": 0.0, "worst_second_percent": 0.4,
            "longest_stall_ms": 0.0}
    BAD = dict(HELD, stalled_percent=8.0)

    def test_speed_held(self):
        """It is the time of the command that counts, not that of the boot"""
        pi = FakePi()
        self.assertEqual(self.run_test(self.LIMITED, pi,
                                       speeds=[self.BAD, self.HELD]), 0)
        self.assertEqual(self.result["speed_limits"],
                         [{"wanted": "fp", "held": True, **self.HELD}])
        self.assertEqual(pi.done, [
            ("start", "fast"), ("shell", "one"), ("measure",),
            ("ssh", "work"), ("measure",), *self.COLLECT, ("stop",)])

    def test_speed_not_held(self):
        """A pass at a speed that was not the one asked for is no pass"""
        for status in ({}, self.BAD, dict(self.HELD, too_slow_percent=8.0),
                       dict(self.HELD, worst_second_percent=20.0)):
            for code, expected in (0, 125), (3, 3):
                with self.subTest(status=status, code=code):
                    self.assertEqual(self.run_test(
                        self.LIMITED, FakePi(code=code),
                        speeds=[self.HELD, status]), expected)
                    self.assertFalse(self.result["speed_limits"][0]["held"])
                    self.assertEqual(self.result["exit_code"], code)
                self.doCleanups()
                self.setUp()

    def test_speed_events(self):
        """Each limit is judged by its own time"""
        text = self.LIMITED + "".join(
            f"[[event]]\nat = {at}\nspeed = {speed}\n"
            for at, speed in ((0.5, 0.2), (1, '"off"')))
        with mock.patch.object(lab, "set_speed"):
            self.assertEqual(self.run_test(text, FakePi(), speeds=[
                {}, self.HELD, {}, self.BAD]), 125)
        self.assertEqual([(limit["wanted"], limit["held"]) for limit in
                          self.result["speed_limits"]],
                         [("fp", True), ("0.2", False)])


# In place of rpi5-boot: it has a file to say which process is QEMU's, which
# is itself, and does nothing until it is ended
FAKE_BOOT = """
import os, sys, time
with open("qemu.pid", "w") as file:
    file.write(str(os.getpid()))
while os.path.exists("stay"):
    time.sleep(0.02)
"""


class MachineTest(unittest.TestCase):

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        self.pi = lab.Pi(self.tmp / "pi")
        self.pi.path.mkdir()
        self.pi.card.write_bytes(b"card")
        (self.pi.path / "stay").touch()
        boot = self.tmp / "boot.py"
        boot.write_text(FAKE_BOOT)
        patch = mock.patch.object(lab, "BOOT", boot)
        patch.start()
        self.addCleanup(patch.stop)

    def start(self, *argv):
        with mock.patch.object(sys, "argv", [
                "rpi5-lab", "start", str(self.pi.path), "--qemu",
                sys.executable, *argv]), \
             redirect_stderr(io.StringIO()) as log:
            code = lab.main()
        return code, log.getvalue()

    def wait_for_qemu(self):
        end = time.monotonic() + 30
        while not (self.pi.path / "qemu.pid").exists():
            self.assertLess(time.monotonic(), end)
            time.sleep(0.02)

    def test_on_and_off(self):
        self.assertEqual(self.start("--no-wait")[0], 0)
        self.addCleanup((self.pi.path / "stay").unlink, missing_ok=True)
        self.assertEqual(self.pi.state["mode"], "exact")
        self.assertIn("is on", self.start("--no-wait")[1])
        self.wait_for_qemu()
        lab.kill(self.pi)
        self.assertIsNone(self.pi.state)
        self.assertFalse((self.pi.path / "machine.json").exists())
        self.assertEqual(self.start("--no-wait")[0], 0)
        (self.pi.path / "stay").unlink()        # it goes off by itself
        self.assertTrue(lab.wait_off(self.pi, 30))

    def test_card_speed(self):
        """Held where the guest's time is the host's, and only there"""
        for argv, speed in (((), "host"), (("--mode", "fast"), "pi5")):
            with mock.patch.object(lab, "accelerator", return_value="kvm"):
                self.assertEqual(self.start("--no-wait", *argv)[0], 0)
            log = (self.pi.path / "console.log").read_text()
            self.assertIn(f"--sd-speed {speed} ",
                          log.rsplit("\n--- ", 1)[1])
            self.wait_for_qemu()
            lab.kill(self.pi)

    def test_does_not_answer(self):
        """A machine that does not come up is not left on"""
        with mock.patch.object(lab.Pi, "ssh", side_effect=AssertionError):
            code, log = self.start("--boot-timeout", "0")
        self.addCleanup((self.pi.path / "stay").unlink, missing_ok=True)
        self.assertEqual(code, 125)
        self.assertIn("did not answer", log)
        self.assertIsNone(self.pi.state)

    def test_stale_files(self):
        """After the host went down, the numbers in the files may be those of
        others' processes"""
        with subprocess.Popen([sys.executable, "-c", "input()"],
                              stdin=subprocess.PIPE) as other:
            (self.pi.path / "machine.json").write_text(json.dumps(
                {"pid": other.pid, "port": 1, "mode": "exact"}))
            (self.pi.path / "qemu.pid").write_text(str(other.pid))
            self.assertIsNone(self.pi.state)
            with self.assertRaisesRegex(lab.LabError, "is off"):
                lab.kill(self.pi)
            self.assertIsNone(other.poll())
            other.communicate(b"\n")

    def test_does_not_end(self):
        self.assertEqual(self.start("--no-wait")[0], 0)
        self.addCleanup((self.pi.path / "stay").unlink, missing_ok=True)
        self.assertFalse(lab.wait_off(self.pi, 0))
        self.wait_for_qemu()
        lab.kill(self.pi)

    def test_clone(self):
        for name, text in (("key", "k"), ("key.pub", "p"),
                           ("known_hosts", "h")):
            (self.pi.path / name).write_text(text)
        new = lab.Pi(self.tmp / "new")
        lab.clone(self.pi, new)
        self.assertEqual({path.name: path.read_text()
                          for path in new.path.iterdir()},
                         {"card.img": "card", "key": "k", "key.pub": "p",
                          "known_hosts": "h"})
        with self.assertRaisesRegex(lab.LabError, "already"):
            lab.clone(self.pi, new)
        self.assertEqual(self.start("--no-wait")[0], 0)
        self.addCleanup((self.pi.path / "stay").unlink, missing_ok=True)
        with self.assertRaisesRegex(lab.LabError, "is on"):
            lab.clone(self.pi, lab.Pi(self.tmp / "third"))
        self.wait_for_qemu()
        lab.kill(self.pi)

    def test_clone_fails(self):
        """It leaves no half a card that looks like one"""
        def fail(_source, dest):
            Path(dest).write_bytes(b"ca")
            raise OSError(28, "No space left on device")
        new = lab.Pi(self.tmp / "new")
        with mock.patch.object(lab, "copy_image", fail), \
             self.assertRaises(OSError):
            lab.clone(self.pi, new)
        self.assertEqual(list(new.path.iterdir()), [])

    @unittest.skipUnless(sys.platform == "darwin", "macOS's cp shares blocks")
    def test_shared_copy(self):
        """Whatever other cp is first in PATH"""
        other = self.tmp / "cp"
        other.write_text("#!/bin/sh\nexit 1\n")
        other.chmod(0o755)
        with mock.patch.dict(os.environ, PATH=str(self.tmp)), \
             mock.patch.object(lab.shutil, "copyfile",
                               side_effect=AssertionError):
            lab.copy_image(self.pi.card, self.tmp / "copy")
        self.assertEqual((self.tmp / "copy").read_bytes(), b"card")

    def test_no_calibration(self):
        """A test that needs one leaves no folder of results"""
        scenario = self.tmp / "x.toml"
        scenario.write_text('[machine]\nmode = "fast"\n[run]\ncommand = "x"\n'
                            '[[event]]\nat = 1\nspeed = "fp"\n')
        with mock.patch.object(sys, "argv", [
                "rpi5-lab", "test", str(self.pi.path), str(scenario)]), \
             redirect_stderr(io.StringIO()) as log:
            self.assertEqual(lab.main(), 125)
        self.assertIn("calibrate", log.getvalue())
        self.assertEqual(list(self.pi.path.glob("results*")), [])

    def test_speed(self):
        """"status" says the speed that was last set"""
        state = {"pid": 1, "port": 1, "mode": "fast", "accel": "hvf",
                 "speed": "off"}
        (self.pi.path / "machine.json").write_text(json.dumps(state))
        with mock.patch.object(lab.subprocess, "run") as run, \
             mock.patch.object(lab.Pi, "need_on", return_value=state):
            run.return_value.returncode = 0
            lab.set_speed(self.pi, "fp")
        self.assertEqual(json.loads(
            (self.pi.path / "machine.json").read_text())["speed"], "fp")


@unittest.skipUnless(HAVE_MTOOLS, "needs mtools")
class PrepareTest(unittest.TestCase):

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        self.pi = lab.Pi(self.tmp / "pi")

    def prepare(self, image, size=1):
        with redirect_stderr(io.StringIO()) as log, \
             mock.patch.object(sys, "argv", [
                 "rpi5-lab", "prepare", str(self.pi.path), str(image),
                 "--size", str(size)]):
            return lab.main(), log.getvalue()

    def assert_nothing_left(self):
        left = [path.name for path in self.pi.path.glob("card*")]
        self.assertEqual(left, [])

    def test_prepare(self):
        image = self.tmp / "os.img"
        make_card(image, {"user-data": b"#cloud-config\n"})
        before = image.read_bytes()
        self.assertEqual(self.prepare(image), (0, ""))
        self.assertEqual(self.pi.card.stat().st_size, 1 << 30)
        said = read_card_file(self.pi.card, "user-data").decode()
        self.assertIn((self.pi.path / "key.pub").read_text().strip(), said)
        self.assertEqual(image.read_bytes(), before)
        code, log = self.prepare(image)
        self.assertEqual(code, 125)
        self.assertIn("already has a Pi", log)

    def test_refusals(self):
        """Its own errors, 125, leave no half a card"""
        old = self.tmp / "old.img"
        make_card(old, {"config.txt": b""})
        no_card = self.tmp / "no-card"
        no_card.write_bytes(bytes(4096))
        for image, why in ((old, "no user-data"), (no_card, "cannot read"),
                           (self.tmp / "nowhere.img", "nowhere.img")):
            with self.subTest(image.name):
                code, log = self.prepare(image)
                self.assertEqual(code, 125, log)
                self.assertIn(why, log)
                self.assert_nothing_left()

    def test_copy_fails(self):
        def fail(_source, dest):
            Path(dest).write_bytes(b"half")
            raise OSError(28, "No space left on device")
        image = self.tmp / "os.img"
        make_card(image, {"user-data": b""})
        with mock.patch.object(lab, "copy_image", fail):
            code, log = self.prepare(image)
        self.assertEqual(code, 125)
        self.assertIn("No space left", log)
        self.assert_nothing_left()

    def test_no_tool(self):
        image = self.tmp / "os.img"
        make_card(image, {"user-data": b""})
        run = subprocess.run

        def without(command, **options):
            if command[0] == "ssh-keygen":
                raise FileNotFoundError(2, "No such file", command[0])
            return run(command, **options)
        with mock.patch.object(lab.subprocess, "run", without):
            code, log = self.prepare(image)
        self.assertEqual(code, 125)
        self.assertIn("ssh-keygen", log)
        self.assert_nothing_left()


class ShellTest(unittest.TestCase):
    """What "run" makes of its words"""

    def main(self, *argv, result=(0, None)):
        with mock.patch.object(lab.Pi, "shell", return_value=result) as \
                shell, mock.patch.object(sys, "argv", ["rpi5-lab", *argv]), \
             redirect_stderr(io.StringIO()) as self.log:
            code = lab.main()
        self.calls = [(call.args, call.kwargs) for call in
                      shell.call_args_list]
        return code

    def words(self, *argv):
        self.assertEqual(self.main("run", *argv, result=(5, None)), 5)
        (args, _), = self.calls
        return args[:2]

    def test_options_of_the_command(self):
        for argv, line in (
                (("./my-program", "--option"), "./my-program --option"),
                (("./p", "--timeout", "5"), "./p --timeout 5"),
                (("--", "./p", "--timeout", "5"), "./p --timeout 5"),
                (("./p", "a b", "--", "-c"), "./p 'a b' -- -c"),
                (("ls; true",), "ls; true"),
                (("--", "ls; true"), "ls; true")):
            with self.subTest(argv):
                self.assertEqual(self.words("d", *argv), (line, None))

    def test_timeout(self):
        self.assertEqual(self.words("--timeout", "5", "d", "./p", "-x"),
                         ("./p -x", 5))

    def test_refused(self):
        for argv in ("d",), ("d", "--"), ("d", "--timeout", "5", "x"):
            with self.subTest(argv):
                self.assertEqual(self.main("run", *argv), 125)
                self.assertEqual(self.calls, [])

    def test_machine_ends(self):
        """255 is of ssh when the machine is not there any more"""
        self.assertEqual(self.main("run", "d", "x", result=(255, None)), 125)
        with mock.patch.object(lab.Pi, "need_answer"):
            self.assertEqual(self.main("run", "d", "x", result=(255, None)),
                             255)

    def test_no_end(self):
        """124, after the program in the guest was told to end: with ssh
        alone it would go on"""
        with mock.patch.object(lab.Pi, "need_on",
                               return_value={"port": 1}), \
             mock.patch.object(lab.Pi, "end") as end, \
             mock.patch.object(lab.Pi, "ssh_options", return_value=[]), \
             tempfile.TemporaryDirectory() as tmp, \
             redirect_stderr(io.StringIO()), \
             mock.patch.object(sys, "argv", ["rpi5-lab", "run", "--timeout",
                                             "0.2", tmp, "x"]):
            ssh = Path(tmp, "ssh")
            ssh.write_text("#!/bin/sh\nexec sleep 100\n")
            ssh.chmod(0o755)
            with mock.patch.dict(os.environ, PATH=tmp + ":" +
                                 os.environ["PATH"]):
                self.assertEqual(lab.main(), 124)
        end.assert_called_once()

    @unittest.skipUnless(sys.platform == "linux", "needs procps, as a guest")
    def test_ends_in_guest(self):
        """The line that ends a command, with the one it ends, run here: the
        process is one that does not mind losing its ssh"""
        with tempfile.TemporaryDirectory() as tmp:
            began, ended = Path(tmp, "began"), Path(tmp, "ended")
            script = f"trap 'touch {ended}; exit' TERM; touch {began}; " \
                "while :; do sleep 0.1; done"
            group = f"test-{os.getpid()}"
            with subprocess.Popen(["sh", "-c", lab.in_group(script, group)],
                                  start_new_session=True) as proc:
                while not began.exists():
                    time.sleep(0.02)
                subprocess.run(["bash", "-c", lab.end_group(group).replace(
                    "sudo ", "")], check=False, timeout=60)
                try:
                    proc.wait(30)
                finally:
                    proc.kill()
            self.assertTrue(ended.exists())


class CommandLineTest(unittest.TestCase):

    def arguments(self, *argv):
        return lab.MachineOptions.of(
            lab.parser().parse_args(["start", "dir", *argv]))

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
                     "--speed needs --mode fast"),
                    (["start", tmp, "--mode", "slow"], "--mode"),
                    (["start", tmp, "--sd-speed", "pi5"],
                     "--sd-speed pi5 needs --mode fast"),
                    (["fly", tmp], "fly"),
                    (["test", tmp, "nowhere.toml"], "nowhere.toml"),
                    (["test", tmp, "x", "--", "-seed", "1"], "-seed 1"),
                    (["link", tmp, "sideways"], "sideways")):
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
                devices = [word for option in lab.device_options(
                               scenario.devices, self.tmp)
                           for word in ("-device", option)]
                commands = [{"execute": "qmp_capabilities"}]
                for event in scenario.events:
                    if event.action == "set":
                        name, value = event.arguments
                        ident, name = lab.Pi.property_path(name)
                        commands.append({"execute": "qom-set", "arguments": {
                            "path": ident, "property": name,
                            "value": value}})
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
