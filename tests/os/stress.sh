#!/bin/bash
# shellcheck disable=SC2329
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Jaume Puig
#
# Load the CPUs, the SD card, the network, the sound card and the SPI bus at
# once for MINUTES, or those of them in CHECKS, and check what each brings
# back. For run.py.

MINUTES=${MINUTES:-30}
CHECKS=${CHECKS:-cpu disk network sound spi}
export LC_ALL=C
dir=$(mktemp -d /var/tmp/stress.XXXX) && cd "$dir" || exit 1
end=$((SECONDS + MINUTES * 60))
started=$(date +%s)

# All but what Linux says of its own sound driver at each start of the sound
problems() {
    dmesg --level=emerg,alert,crit,err,warn |
        grep -v -e 'supported burst length' -e 'dw_axi_dma_set_hw_desc: '
}
problems >before

# Run a check until the time is up; it fails for good the first time it does
repeat() {
    local name=$1 rounds=0
    while [ $SECONDS -lt $end ]; do
        if ! "$name" >"$name.$2.out" 2>&1; then
            echo "FAIL $name.$2 in round $rounds: $(tail -3 "$name.$2.out")"
            touch failed
            return
        fi
        rounds=$((rounds + 1))
    done
    echo "OK   $name.$2: $rounds rounds"
}

work() {
    python3 - <<'P'
import hashlib
import math
data = bytes(range(256)) * 4096
for _ in range(100):
    data = hashlib.sha256(data).digest() * 32768
total = sum(math.sin(i) * math.sqrt(i) for i in range(1000000))
print(hashlib.sha256(data).hexdigest(), total.hex())
P
}

# The same work has the same result on every core
cpu() {
    test "$(work)" = "$expected"
}

disk() {
    head -c 128M /dev/urandom >disk.data &&
    sha256sum disk.data >disk.sum && sync disk.data &&
    echo 1 >/proc/sys/vm/drop_caches && sha256sum -c disk.sum
}

network() {
    test "$(curl -sS --max-time 60 "$BLOB" | sha256sum | cut -d' ' -f1)" = \
         "$(curl -sS --max-time 60 "$BLOB.sha256")"
}

centiseconds() {
    local up
    read -r up _ </proc/uptime
    echo "${up/./}"
}

# Ten seconds of sound take ten seconds, however busy the machine is, and up
# to a period more. The clock is the one that NTP does not set.
sound() {
    local from to
    from=$(centiseconds)
    head -c 1920000 /dev/zero |
        timeout 40 aplay -q -D "plughw:$card" -t raw -f S16_LE -r 48000 -c 2 \
        || return
    to=$(centiseconds)
    echo "$((to - from)) cs"
    [ $((to - from)) -ge 995 ] && [ $((to - from)) -le 1200 ]
}

# The controller's own loop
spi() {
    python3 - <<'P'
import ctypes
import fcntl
import os
import struct
# linux/spi/spidev.h
SPI_IOC_WR_MODE, SPI_LOOP = 0x40016b01, 0x20
SPI_IOC_MESSAGE_1 = 0x40206b00
f = os.open("/dev/spidev0.0", os.O_RDWR)
fcntl.ioctl(f, SPI_IOC_WR_MODE, bytes([SPI_LOOP]))
for _ in range(100):
    tx = ctypes.create_string_buffer(os.urandom(4000), 4000)
    rx = ctypes.create_string_buffer(4000)
    fcntl.ioctl(f, SPI_IOC_MESSAGE_1, bytearray(struct.pack(
        "QQIIHBBBBBB", ctypes.addressof(tx), ctypes.addressof(rx), 4000,
        10000000, 0, 8, 0, 0, 0, 0, 0)))
    assert rx.raw == tx.raw
P
}

expected=$(work)
card=$(aplay -l 2>/dev/null | awk -F'[ :]' '/^card/ { print $2; exit }')
for name in $CHECKS; do
    case $name in
    cpu)
        for n in 1 2 3; do repeat cpu $n & done ;;
    sound)
        [ -n "$card" ] || { echo "SKIP sound"; continue; } ;;
    spi)
        [ -e /dev/spidev0.0 ] || { echo "SKIP spi"; continue; } ;;
    esac
    repeat "$name" 0 &
done
wait

echo "elapsed: $SECONDS s by the monotonic clock," \
     "$(($(date +%s) - started)) s by the wall clock"
uptime
free -m | grep Mem
echo "new kernel messages:"
problems | diff before - | grep '^>'
systemctl --failed --no-legend
status=0
[ -e failed ] && status=1
rm -r "$dir"
exit $status
