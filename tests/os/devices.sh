#!/bin/bash
# shellcheck disable=SC2016
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Jaume Puig
#
# Use each of the machine's devices once, through Linux's drivers. For run.py.
# Those that come from QEMU's options (see docs/system/arm/raspi.rst) are left
# out if they are not there; the I2S one needs a sound card in config.txt.

export LC_ALL=C
status=0

# Run a command, and show the last line it says, or the last two if it fails
check() {
    local name=$1 out
    shift
    if out=$(timeout 40 bash -c "$*" 2>&1); then
        echo "OK   $name: $(tail -1 <<<"$out" | cut -c1-110)"
    else
        echo "FAIL $name: $(tail -2 <<<"$out" | tr '\n' ' ' | cut -c1-200)"
        status=1
    fi
}

# The same if the command @2 finds the device
check_if() {
    if bash -c "$2" >/dev/null 2>&1; then
        check "$1" "$3"
    else
        echo "SKIP $1"
    fi
}

systemctl is-system-running --wait >/dev/null
echo "$(tr -d '\0' </proc/device-tree/model), Linux $(uname -r)"

check cores 'test $(nproc) = 4 && nproc'
check memory 'free -m | grep Mem'
check timer 'dmesg | grep -m1 "arch_timer: cp15"'
check interrupts 'grep -m1 -i GIC /proc/interrupts'
# Not with -accel hvf
check_if pmu '! dmesg | grep "failed to probe PMU"' \
    'dmesg | grep -i "PMU driver"'
check rng 'dd if=/dev/hwrng of=/dev/null bs=4k count=8'
check rtc 'cat /sys/class/rtc/rtc0/date /sys/class/rtc/rtc0/time'
check watchdog 'cat /sys/class/watchdog/watchdog0/identity'
check temperature 'grep -E "^[0-9]+$" /sys/class/thermal/thermal_zone0/temp'
check cpufreq 'cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq'
for command in version measure_temp get_throttled; do
    check "vcgencmd-$command" "vcgencmd $command"
done

check sd 'x=$(mktemp -p /var/tmp) &&
    dd if=/dev/zero of=$x bs=1M count=64 oflag=direct &&
    dd if=$x of=/dev/null bs=1M iflag=direct; s=$?; rm $x; exit $s'
check pcie 'lspci | grep .'
check ethernet 'ip -4 -o addr show eth0 | grep inet'
check ptp 'ethtool -T eth0 | grep hardware-receive && ls /dev/ptp0'
check http 'curl -sS --max-time 30 "$BLOB.sha256" | grep -E "^[0-9a-f]{64}$"'
check gpio 'pinctrl set 17 op dh && pinctrl get 17 | grep hi &&
    pinctrl set 17 op dl && pinctrl get 17 | grep lo'
# The firmware's tree leaves these disabled unless config.txt asks for them
check_if pwm 'ls -d /sys/class/pwm/pwmchip*' 'cd "$(ls -d /sys/class/pwm/pwmchip* | head -1)" &&
    { [ -d pwm0 ] || echo 0 >export; } && echo 1000000 >pwm0/period &&
    echo 500000 >pwm0/duty_cycle && cat pwm0/duty_cycle'
check_if fan 'ls -d /sys/class/pwm/pwmchip*' 'grep -l pwmfan /sys/class/hwmon/hwmon*/name'
check adc 'grep -l rp1_adc /sys/class/hwmon/hwmon*/name'
check dma 'ls /sys/class/dma | grep .'
check power-button 'grep -i pwr_button /proc/bus/input/devices'
check led 'ls /sys/class/leds | grep ACT'

check_if spi 'ls /dev/spidev0.0' 'ls /dev/spidev0.*'
check_if i2c 'ls /dev/i2c-1' 'i2cdetect -y 1'
check_if i2s 'ls /sys/bus/platform/drivers/designware-i2s | grep 1f' \
    'aplay -l | grep ^card'
check_if usb-disk 'ls /dev/sda' 'dd if=/dev/sda of=/dev/null bs=1M count=16'
check_if nvme 'ls /dev/nvme0n1' \
    'dd if=/dev/nvme0n1 of=/dev/null bs=1M count=16 iflag=direct'
check_if usb-keyboard 'grep -i keyboard /proc/bus/input/devices' \
    'grep -i keyboard /proc/bus/input/devices'

echo "kernel messages:"
dmesg --level=emerg,alert,crit,err,warn | cut -c1-170 | head -40
systemctl --failed --no-legend
exit $status
