#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Jaume Puig
#
# Run one benchmark that has a published Raspberry Pi 5 result, by elapsed time.
#   int     7-Zip 16.02, one thread, total MIPS
#   int4    the same with four threads
#   fp      Linpack 100, double precision, unrolled, MFLOPS
#   memcpy  libc memcpy between two 32 MiB buffers, MB/s
set -euo pipefail
cd "$(dirname "$0")"

seven_zip() { ./7za b -mmt="$1" | awk '/^Tot:/ { print $4 }'; }

case ${1:-} in
    int) seven_zip 1 ;;
    int4) seven_zip 4 ;;
    fp)
        # Linpack prints a line per number of repetitions; the last is the longest.
        # It is declared "void main", so its exit status means nothing.
        printf '100\nq\n' | { ./linpack || true; } |
            awk 'NF == 6 && $6 + 0 > 0 { k = $6 } END { printf "%.0f\n", k / 1000 }' ;;
    memcpy) ./memcpy ;;
    *) echo "usage: bench.sh int|int4|fp|memcpy" >&2; exit 2 ;;
esac
