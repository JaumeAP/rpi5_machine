#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Fetch the sources the model is compared against. The PDFs under CC BY-ND
# and the Linux definitions are committed; the other PDFs, whose licence does
# not clearly allow redistribution, are fetched here and ignored by git.
set -euo pipefail
cd "$(dirname "$0")"
PI=https://datasheets.raspberrypi.com
LINUX=https://raw.githubusercontent.com/raspberrypi/linux/rpi-6.18.y

get() { [ -s "$2" ] || { curl -fsSL -o "$2.tmp" "$1" && mv "$2.tmp" "$2"; }; }

for p in rp1/rp1-peripherals.pdf rp2040/rp2040-datasheet.pdf \
         cm5/cm5-datasheet.pdf bcm2711/bcm2711-peripherals.pdf \
         rpi5/raspberry-pi-5-product-brief.pdf \
         rpi5/raspberry-pi-5-mechanical-drawing.pdf; do
    get "$PI/$p" "${p##*/}"
done
for f in arch/arm64/boot/dts/broadcom/{bcm2712.dtsi,bcm2712-rpi-5-b.dts,rp1.dtsi} \
         include/dt-bindings/mfd/rp1.h include/dt-bindings/clock/rp1.h \
         drivers/clk/clk-rp1.c drivers/pinctrl/pinctrl-rp1.c; do
    get "$LINUX/$f" "linux/$(echo "$f" | tr / _)"
done
