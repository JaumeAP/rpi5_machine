#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Jaume Puig
#
# Fetch and build the benchmarks in the guest, in this folder. Needs a compiler,
# gcc-12 (as in the published Linpack result) and the network. No root access.
set -euo pipefail
cd "$(dirname "$0")"

fetch() { # url sha256 file
    curl -fsSL -o "$3" "$1"
    echo "$2  $3" | sha256sum -c --quiet
}
fetch https://deb.debian.org/debian/pool/main/p/p7zip/p7zip-full_16.02%2Bdfsg-8_arm64.deb \
    f2f18a83a5b1157876401fa7d5ad04b0f7d891642c021de7cfbe07cd847bd8be p7zip.deb
fetch https://www.netlib.org/benchmark/linpackc.new \
    a63f2ec86512959f1fd926bfafb85905b2d7b7402942ffae3af374d48745e97e linpackc.new
dpkg-deb --fsys-tarfile p7zip.deb | tar -x --strip-components=4 ./usr/lib/p7zip/7za
# The program is from 1992, hence -w.
gcc-12 -w -O3 -DDP -DUNROLL -o linpack -x c linpackc.new -x none wallclock.c -lm
gcc -O2 -Wall -Wextra -o memcpy memcpy.c
echo "the benchmarks are ready"
