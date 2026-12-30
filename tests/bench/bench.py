#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Time a Linux boot and some work in it on raspi5b, on the host's clock.

    bench.py QEMU ASSETS [RUNS] [QEMU-ARGUMENT...]

ASSETS holds kernel8.img, bcm2712-rpi-5-b.dtb and rootfs.cpio.gz, the
files test_raspi5b.py pins.  It prints the median seconds of RUNS boots.
"""

import os
import select
import statistics
import subprocess
import sys
import time

WORK = {
    "shell": "i=0; while [ $i -lt 200000 ]; do i=$((i+1)); done",
    "sha256": "dd if=/dev/zero bs=1M count=200 2>/dev/null | sha256sum",
    "memory": "dd if=/dev/zero of=/dev/null bs=1M count=4000 2>/dev/null",
    "exec": "i=0; while [ $i -lt 1000 ]; do /bin/true; i=$((i+1)); done",
    "smp": "for c in 1 2 3 4; do dd if=/dev/zero bs=1M count=100 "
           "2>/dev/null | sha256sum & done; wait",
}


def wait_for(proc, pattern, seen, timeout=600):
    end = time.monotonic() + timeout
    while pattern not in seen:
        if not select.select([proc.stdout], [], [], end - time.monotonic())[0]:
            raise TimeoutError(pattern)
        data = os.read(proc.stdout.fileno(), 65536)
        if not data:
            raise RuntimeError(f"QEMU ended before {pattern}: {seen[-2000:]}")
        seen += data
    return seen[seen.index(pattern) + len(pattern):]


def run(qemu, assets, extra):
    start = time.monotonic()
    proc = subprocess.Popen(
        [qemu, "-M", "raspi5b", "-display", "none", "-serial", "stdio",
         "-monitor", "none", "-no-reboot",
         "-kernel", f"{assets}/kernel8.img",
         "-dtb", f"{assets}/bcm2712-rpi-5-b.dtb",
         "-initrd", f"{assets}/rootfs.cpio.gz",
         "-append", "console=ttyAMA10,115200 panic=-1 noreboot", *extra],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)
    try:
        seen = wait_for(proc, b"Boot successful.", b"")
        times = {"boot": time.monotonic() - start}
        time.sleep(1)
        for n, (name, command) in enumerate(WORK.items()):
            mark = f"END-{n}".encode()
            start = time.monotonic()
            # The quotes keep the echoed command from matching the mark
            proc.stdin.write(f'{command}; echo E""ND-{n}\n'.encode())
            seen = wait_for(proc, mark, seen)
            times[name] = time.monotonic() - start
        # A clean exit, which a build for profiling needs to write its counts
        proc.stdin.write(b"poweroff\n")
        while proc.stdout.read(65536):
            pass
        proc.wait(timeout=600)
        return times
    finally:
        proc.kill()
        proc.wait()


def main(qemu, assets, runs="3", *extra):
    results = [run(qemu, assets, extra) for _ in range(int(runs))]
    for name in results[0]:
        values = [r[name] for r in results]
        print(f"{name:8} {statistics.median(values):7.2f} s"
              f"   ({min(values):.2f}-{max(values):.2f})", flush=True)


if __name__ == "__main__":
    main(*sys.argv[1:])
