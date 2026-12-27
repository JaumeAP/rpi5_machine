#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run QEMU, and move the machine to a new QEMU process again and again.

    moving.py EVERY COUNT QEMU [ARGUMENT...]

Every @EVERY seconds, the machine stops, its state goes to a file, its QEMU
quits, and a new one started with the same arguments goes on from the file.
Whatever a device leaves out of its state is lost there, as the new QEMU
starts with every device reset.

To its caller, this is one run of QEMU: the processes have its standard input
and output in turn, and the last one's exit status is this program's. The
number of moves is written to the file @COUNT. The guest must not look at the
time of day: pass '-rtc clock=vm', or that goes on during a move.
"""

import json
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path


class Exited(Exception):
    """QEMU ended by itself, as the guest powered off"""


class Machine:
    def __init__(self, args, qmp, state=None):
        # Without its caller to kill it, QEMU would outlive this program
        cmd = [*args, "-run-with", "exit-with-parent=on",
               "-qmp", f"unix:{qmp}"]
        if state:
            cmd += ["-incoming", f"file:{state}"]
        self.server = listen(qmp)
        self.proc = subprocess.Popen(cmd)

    def connect(self):
        self.server.settimeout(1)
        while True:
            try:
                self.sock, _ = self.server.accept()
                break
            except TimeoutError:
                if self.proc.poll() is not None:
                    raise Exited from None
        self.server.close()
        self.sock.settimeout(None)
        self.qmp = self.sock.makefile("rw")
        self.read()                     # the greeting
        self.execute("qmp_capabilities")

    def read(self):
        try:
            line = self.qmp.readline()
        except ConnectionError:
            line = ""
        if not line:
            raise Exited
        return json.loads(line)

    def execute(self, command, **arguments):
        try:
            self.qmp.write(json.dumps({"execute": command,
                                       "arguments": arguments}) + "\n")
            self.qmp.flush()
        except (BrokenPipeError, ConnectionError):
            raise Exited from None
        while True:
            message = self.read()
            if "error" in message:
                sys.exit(f"moving.py: {command}: {message['error']['desc']}")
            if "return" in message:
                return message["return"]

    def save(self, state):
        self.execute("stop")
        self.execute("migrate", uri=f"file:{state}")
        while True:
            status = self.execute("query-migrate")
            if status["status"] == "completed":
                break
            if status["status"] == "failed":
                sys.exit(f"moving.py: {status.get('error-desc')}")
            time.sleep(0.01)
        self.execute("quit")
        self.proc.wait()

    def resume(self):
        """Go on once the state is loaded"""
        while self.execute("query-status")["status"] == "inmigrate":
            time.sleep(0.01)
        if self.execute("query-status")["status"] != "running":
            self.execute("cont")


def listen(path):
    path.unlink(missing_ok=True)
    server = socket.socket(socket.AF_UNIX)
    server.bind(str(path))
    server.listen()
    return server


def main():
    every, count, *args = sys.argv[1:]
    moves = 0
    with tempfile.TemporaryDirectory() as tmp:
        qmp, state = Path(tmp) / "qmp", Path(tmp) / "state"
        machine = Machine(args, qmp)
        try:
            machine.connect()
            while True:
                try:
                    machine.proc.wait(float(every))
                    break
                except subprocess.TimeoutExpired:
                    pass
                machine.save(state)
                moves += 1
                Path(count).write_text(str(moves))
                machine = Machine(args, qmp, state)
                machine.connect()
                machine.resume()
        except Exited:
            pass
        return machine.proc.wait()


if __name__ == "__main__":
    sys.exit(main())
