#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Stress the RP1 registers of QEMU's raspi5b against the datasheets.

    stress.py QEMU RP1.json RP2040.json REPORT.json [ROUNDS] [SEED]

For every register a datasheet table describes: compare the reset value,
then write patterns through the plain address and, where the block has
them, the XOR, set and clear aliases.  After every write the RW bits must
hold the written value and the reserved bits must read 0.  RO, write-clear
and self-clearing bits depend on the hardware's state, so only their reset
values are compared.  The UART, I2C, SPI and ADC tables are the RP2040's,
which has earlier versions of the same IP: their findings are hints.
"""

import json
import random
import re
import subprocess
import sys

PERIPH = 0x1F_0000_0000
XOR, SET, CLR = 0x1000, 0x2000, 0x3000

# datasheet, block: instances' offsets in BAR1, atomic aliases
BLOCKS = {
    ("rp1", "IO_BANK0"): ([0x0D0000], True),
    ("rp1", "PADS_BANK0"): ([0x0F0000], True),
    ("rp1", "PWM"): ([0x098000, 0x09C000], True),
    ("rp1", "TICKS"): ([0x174000], True),
    ("rp1", "DMA_TICK"): ([0x158000], True),
    ("rp1", "PCIE_CFG"): ([0x108000], True),
    ("rp1", "ETH_CFG"): ([0x104000], True),
    ("rp2040", "UART"): ([0x030000 + n * 0x4000 for n in range(6)], False),
    ("rp2040", "I2C"): ([0x070000 + n * 0x4000 for n in range(7)], False),
    ("rp2040", "SSI"): ([0x04C000] + [0x050000 + n * 0x4000
                                      for n in (0, 1, 2, 3, 5, 6)], False),
    ("rp2040", "ADC"): ([0x0C8000], True),
}


class QTest:
    def __init__(self, qemu):
        self.proc = subprocess.Popen(
            [qemu, "-machine", "raspi5b,pcie2-preinit=on", "-m", "1G",
             "-accel", "qtest", "-qtest", "stdio", "-qtest-log", "/dev/null",
             "-display", "none", "-serial", "none", "-monitor", "none"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

    def cmd(self, line):
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        while True:
            reply = self.proc.stdout.readline()
            if not reply:
                raise RuntimeError(f"QEMU died on: {line}")
            if reply.startswith("OK"):
                return reply.split()[1:]

    def read(self, addr):
        return int(self.cmd(f"readl {addr:#x}")[0], 16) & 0xFFFFFFFF

    def write(self, addr, value):
        self.cmd(f"writel {addr:#x} {value:#x}")

    def close(self):
        self.proc.kill()
        self.proc.wait()


def offsets(text):
    """'0x00' or '0x04, 0x08, …, 0x6c, 0x70' to a list"""
    nums = [int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]+", text)]
    if "…" not in text and "..." not in text:
        return nums
    step = nums[1] - nums[0]
    return list(range(nums[0], nums[-1] + 1, step))


def masks(fields):
    """Bit masks of a register: RW, reserved, known reset and its value"""
    rw = reserved = known = reset = 0
    for bits, kind, value in fields:
        hi, _, lo = bits.partition(":")
        lo = int(lo or hi)
        mask = ((1 << (int(hi) - lo + 1)) - 1) << lo
        if kind == "RW":
            rw |= mask
        elif kind == "-":
            reserved |= mask
        if re.fullmatch(r"0x[0-9a-fA-F]+", value):
            known |= mask
            reset |= (int(value, 16) << lo) & mask
    return rw, reserved, known, reset


def stress(qts, addr, atomic, rw, reserved, rounds, rng):
    """Returns the writes done and the first failure of each kind"""
    patterns = [0, 0xFFFFFFFF, 0xAAAAAAAA, 0x55555555]
    patterns += [1 << n for n in range(32)]
    patterns += [rng.getrandbits(32) for _ in range(rounds)]
    original = qts.read(addr)
    failures, count = {}, 0
    ops = [("write", 0, lambda old, v: v)]
    if atomic:
        ops += [("xor", XOR, lambda old, v: old ^ v),
                ("set", SET, lambda old, v: old | v),
                ("clear", CLR, lambda old, v: old & ~v)]
    for name, alias, apply in ops:
        for value in patterns:
            old = qts.read(addr)
            qts.write(addr + alias, value)
            got = qts.read(addr)
            count += 1
            want = apply(old, value) & rw
            if got & rw != want and f"{name}:rw" not in failures:
                failures[f"{name}:rw"] = (value, want, got & rw)
            if got & reserved and f"{name}:reserved" not in failures:
                failures[f"{name}:reserved"] = (value, 0, got & reserved)
    qts.write(addr, original)
    return count, failures


def main(qemu, rp1, rp2040, report, rounds="1000", seed="1"):
    sheets = {"rp1": json.load(open(rp1)), "rp2040": json.load(open(rp2040))}
    rng = random.Random(int(seed))
    results, accesses = [], 0
    for (sheet, block), (bases, atomic) in BLOCKS.items():
        regs = [r for r in sheets[sheet] if r["block"] == block]
        for base in bases:
            qts = QTest(qemu)
            try:
                todo = [(r, off) for r in regs
                        for off in offsets(r["offsets"])]
                first = {off: qts.read(PERIPH + base + off) for _, off in todo}
                for reg, off in todo:
                    rw, reserved, known, reset = masks(reg["fields"])
                    count, failures = stress(qts, PERIPH + base + off, atomic,
                                             rw, reserved, int(rounds), rng)
                    accesses += count
                    if first[off] & known != reset:
                        failures["reset"] = (None, reset, first[off] & known)
                    results.append({
                        "sheet": sheet, "block": block, "base": base,
                        "offset": off, "name": reg["name"],
                        "page": reg["page"], "failures": failures})
            finally:
                qts.close()
        print(f"{sheet} {block}: {len(regs)} descriptions", flush=True)
    with open(report, "w") as f:
        json.dump(results, f, indent=1)
    bad = [r for r in results if r["failures"]]
    print(f"{len(results)} registers, {accesses} writes, {len(bad)} differ")


if __name__ == "__main__":
    main(*sys.argv[1:])
