#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Jaume Puig
"""Play on the I2S sound card in two formats, and after a pause that ends in
a stop: each has to take the time of its samples. For run.py; the card's
config.txt needs a sound card, such as dtoverlay=hifiberry-dac.
"""

import ctypes
import subprocess
import sys
import time
from pathlib import Path

CARDS = sorted(Path("/proc/asound").glob("card[0-9]*"))
S16_LE, INTERLEAVED = 2, 3      # alsa/pcm.h


class Pcm:
    """A sound card's playback through libasound"""

    def __init__(self, name):
        self.alsa = ctypes.CDLL("libasound.so.2")
        self.alsa.snd_strerror.restype = ctypes.c_char_p
        self.alsa.snd_pcm_writei.restype = ctypes.c_long
        self.pcm = ctypes.c_void_p()
        self.call("open", ctypes.byref(self.pcm), name.encode(), 0, 0)

    def call(self, name, *args):
        result = getattr(self.alsa, "snd_pcm_" + name)(*args)
        if result < 0:
            sys.exit(f"FAIL {name}: "
                     f"{self.alsa.snd_strerror(int(result)).decode()}")

    def do(self, name, *args):
        self.call(name, self.pcm, *args)


def check(name, start, least, most):
    took = time.monotonic() - start
    good = least <= took <= most
    print("OK  " if good else "FAIL", f"{name}: {took:.3f} s", flush=True)
    return good


def main():
    if not CARDS:
        sys.exit("there is no sound card")
    card = "hw:" + CARDS[0].name.removeprefix("card")
    good = True

    # The driver pads the last period
    for name, size, rate in ("S16_LE", 2, 48000), ("S32_LE", 4, 96000):
        for _ in range(3):
            start = time.monotonic()
            subprocess.run(["aplay", "-q", "-D", card, "-t", "raw", "-c", "2",
                            "-f", name, "-r", str(rate)],
                           input=bytes(3 * rate * 2 * size), check=True)
            good &= check(f"{name} at {rate} Hz", start, 2.95, 3.3)

    pcm = Pcm(card)
    pcm.do("set_params", S16_LE, INTERLEAVED, 2, 48000, 0, 500000)
    quarter = bytes(4 * 12000), ctypes.c_ulong(12000)
    for _ in range(3):
        pcm.do("writei", *quarter)
        pcm.do("start")
        time.sleep(0.05)
        pcm.do("pause", 1)
        time.sleep(0.05)
        pcm.do("drop")
        pcm.do("prepare")
    start = time.monotonic()
    pcm.do("writei", *quarter)
    pcm.do("drain")
    good &= check("after a pause and a stop", start, 0.24, 0.4)
    pcm.do("close")
    sys.exit(not good)


if __name__ == "__main__":
    main()
