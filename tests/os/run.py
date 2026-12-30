#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Jaume Puig
"""Boot Raspberry Pi OS from a card and run a script in it as root.

    run.py CARD SCRIPT [--seconds N] [--log FILE] [--set NAME=VALUE]
           [-- QEMU-OPTION...]

The card has to log a user in on the serial port by itself, one who may use
sudo without a password. The script writes to the card: give this a copy.
It finds 32 MiB of random data and their SHA-256 at $BLOB and $BLOB.sha256,
which an HTTP server here gives it, as it does the script itself. The exit
status is the script's.
"""

import argparse
import functools
import hashlib
import http.server
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import threading
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
# At the end of what has come: systemd names units such as getty@tty1
PROMPT = re.compile(rb"[\w.-]+@[^\n]*[#$] (\x1b\S*)?\Z")
BEGIN = b"BEGIN\r\n"
EXIT_CODE = re.compile(rb"EXITCODE=(\d+)\r?\n")
ESCAPES = re.compile(r"\x1b\[[?!0-9;]*[a-zA-Z]")
POWEROFF_SECONDS = 60


class QuietHandler(http.server.SimpleHTTPRequestHandler):
    def log_message(self, format, *args):
        pass


def serve(directory, script):
    """Serve @script and the data on the host's loopback, 10.0.2.2 to the
    guest; return their URL"""
    shutil.copyfile(script, Path(directory, "script"))
    data = os.urandom(32 << 20)
    Path(directory, "blob").write_bytes(data)
    Path(directory, "blob.sha256").write_text(
        hashlib.sha256(data).hexdigest() + "\n", encoding="ascii")
    server = http.server.ThreadingHTTPServer(
        ("127.0.0.1", 0), functools.partial(QuietHandler, directory=directory))
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return f"http://10.0.2.2:{server.server_port}"


def run(proc, url, variables, log):
    """Return the script's output and exit status, None if it had no end"""
    # The quotes keep the console's echo of the line from matching
    command = (
        "curl -sS --retry 30 --retry-all-errors --retry-delay 1 "
        f"-o /tmp/script {url}/script && chmod +x /tmp/script && "
        f"echo BE''GIN && sudo {shlex.join(variables)} /tmp/script; "
        "echo EXIT''CODE=$?\n")
    seen, sent = b"", False
    while chunk := proc.stdout.read1(65536):
        log.write(chunk)
        log.flush()
        seen += chunk
        if not sent and PROMPT.search(seen):
            sent, seen = True, b""
            proc.stdin.write(command.encode())
            proc.stdin.flush()
        elif sent and (found := EXIT_CODE.search(seen)):
            output = seen[:found.start()].rpartition(BEGIN)[2]
            return output, int(found[1])
    return seen, None


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    parser.add_argument("card")
    parser.add_argument("script", type=Path)
    parser.add_argument("--seconds", type=float, default=300)
    parser.add_argument("--log", default=os.devnull)
    parser.add_argument("--set", action="append", default=[],
                        metavar="NAME=VALUE", help="for the script")
    # argparse of older Pythons refuses options before those after "--"
    argv = sys.argv[1:]
    end = argv.index("--") if "--" in argv else len(argv)
    args, options = parser.parse_args(argv[:end]), argv[end + 1:]

    with (tempfile.TemporaryDirectory() as directory,
          open(args.log, "wb") as log):
        url = serve(directory, args.script)
        with subprocess.Popen(
                [sys.executable, ROOT / "scripts/rpi5-boot", args.card,
                 "--no-reboot", "--", "-nic", "user", *options],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT) as proc:
            timer = threading.Timer(args.seconds, proc.terminate)
            timer.start()
            try:
                output, status = run(proc, url,
                                     [f"BLOB={url}/blob", *args.set], log)
                text = ESCAPES.sub("", output.decode(errors="replace"))
                print(text.replace("\r", ""))
                if status is None:
                    sys.exit("the script did not end, or had no prompt")
                rest = proc.communicate(b"sudo poweroff\n",
                                        POWEROFF_SECONDS)[0]
                log.write(rest)
            except subprocess.TimeoutExpired:
                sys.exit("the machine did not power off")
            finally:
                timer.cancel()
                proc.terminate()
    sys.exit(status)


if __name__ == "__main__":
    main()
