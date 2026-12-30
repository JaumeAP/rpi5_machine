# Raspberry Pi 5 speed limit for QEMU on Apple Silicon

`pi5-speed` makes any QEMU that runs with `-accel hvf` do about as much work per
second as a Raspberry Pi 5 or Compute Module 5 at 2.4 GHz. It works from outside:
QEMU, the machine type, the guest kernel and the guest programs stay as they are.
It does not work with TCG, which does not use Hypervisor.framework.

`scripts/rpi5-lab` does all of what follows for the machines of this repository:
`rpi5-lab calibrate DIR` once, then `rpi5-lab start DIR --mode fast --speed fp`.

A result under this limit is an estimate. It is never a Raspberry Pi measurement.

## Use

Needs Python 3.9 and clang on the Mac, no root access. `DIR` is a folder of the
QEMU process.

```
pi5-speed --state DIR start -- qemu-system-aarch64 -accel hvf ...   # becomes QEMU
pi5-speed --state DIR install   --ssh "ssh -p 2222 pi@127.0.0.1"    # benchmarks, once
pi5-speed --state DIR calibrate --ssh "ssh -p 2222 pi@127.0.0.1"    # about 20 minutes
pi5-speed --state DIR limit fp        # int, fp, a share such as 0.4, or off
pi5-speed --state DIR status
pi5-speed --state DIR measure         # what status says, and begins it anew
```

1. The guest needs `gcc`, `gcc-12`, `curl` and `dpkg-deb`. The benchmarks are
   fetched by the guest with pinned SHA-256 checksums.
2. The limit can be changed while the guest runs. `start` begins without a limit
   unless `DIR/control` exists already.
3. Calibrate again after a change of Mac, macOS, QEMU version or machine type.
4. The QEMU binary must accept `DYLD_INSERT_LIBRARIES`: signed ad hoc, without the
   hardened runtime.

**Use `fp` for signal processing and for loads with several threads. Use `int` for
one thread of integer code.** `status` tells whether a run is valid, since the last
`limit` or `measure`; `measure` tells it too, and begins anew:

| | |
| --- | --- |
| `too_slow_percent` | periods in which the Mac could not give the wanted speed |
| `stalled_percent` | periods lost because macOS did not run a virtual CPU, or did not take it out of the guest |
| `worst_second_percent` | both, in the worst second of the CPU that had it worst |
| `longest_stall_ms` | the longest time that was lost at once |
| `devices_percent`, `longest_device_ms` | periods lost while QEMU did a device's work, such as reading from the card, and the longest such time. A Pi waits less for its devices |

`rpi5-lab test` measures the time of the command alone. A test that passes fails with
either of the first two above 1 %, the worst second above 2 %, or no answer. That of
the devices does not count: the guest gets less work done for it, never more. It may
be why a program missed a deadline, though.

Measured with four busy CPUs for 20 s at `fp`, on the Mac of the next section at a
load average of 9 to 16, while the QEMU process was stopped on purpose, 12 times:

| Stopped for | `stalled_percent` | `worst_second_percent` | `longest_stall_ms` |
| --- | --- | --- | --- |
| never | 0.01 | 0.1 to 0.2 | 0.15 to 0.17 |
| never, beside 36 busy loops | 0.01 | 0.1 | 0.17 |
| 20 ms | 1.43 | 4.5 | 32 |
| 30 ms, only once | 0.20 | 3.7 | 38 |
| 100 ms | 6.42 | 11.2 | 113 |

## Method

`vcpu-speed.c` is a library that is loaded into QEMU and wraps `hv_vcpu_run`.

1. Time is cut into periods of 500 us. At the start of each, all virtual CPUs are
   taken out of the guest and held for `1 - share` of the period. The guest sees
   slower processors, interrupt handlers and kernel included.
2. While it is held, a virtual CPU runs a fixed calculation, which measures the
   speed of the core it is on. The share follows that speed, because macOS changes
   cores and clocks.
3. The virtual CPUs get a fixed priority (`SCHED_RR`, 47), which any user may ask for.

A control group with `cpu.max` was not used: its quota is for the group, so one
thread of a four-CPU group would run at full speed. It would also leave the kernel
and the interrupts at full speed.

## Calibration

Apple M5 Max, macOS 27.2.1, QEMU 11.2.0, 4 CPUs, Raspberry Pi OS 2026-12-24, kernel
6.18.65+rpt-rpi-2712, measured on 2026-12-28 with a busy Mac (load average 27 to 54
on 18 cores). Median of 3 runs, with the range.

The `raspi-cm5` machine:

| Benchmark | Pi 5, published | `int`, share 0.496 | `fp`, share 0.322 |
| --- | --- | --- | --- |
| 7-Zip 16.02, 1 thread, MIPS | 3305 | 3200 (3191 to 3231), -3 % | 2032 (2027 to 2036), -39 % |
| 7-Zip 16.02, 4 threads, MIPS | 11830 | 16136 (16089 to 16159), +36 % | 10324 (10108 to 10367), -13 % |
| Linpack 100, double, MFLOPS | 4136 | 6379 (6374 to 6420), +54 % | 4234 (4195 to 4258), +2 % |
| memcpy, 32 MiB buffers, MB/s | 6025 | 31424 (31370 to 31570), +422 % | 21257 (21251 to 21293), +253 % |

QEMU's `virt` machine:

| Benchmark | Pi 5, published | `int`, share 0.496 | `fp`, share 0.321 |
| --- | --- | --- | --- |
| 7-Zip 16.02, 1 thread, MIPS | 3305 | 3129 (3125 to 3334), -5 % | 2084 (1883 to 2097), -37 % |
| 7-Zip 16.02, 4 threads, MIPS | 11830 | 17088 (16948 to 17139), +44 % | 11026 (10892 to 11114), -7 % |
| Linpack 100, double, MFLOPS | 4136 | 6251 (6134 to 6512), +51 % | 4108 (4077 to 4266), -1 % |
| memcpy, 32 MiB buffers, MB/s | 6025 | 31304, +420 % | 20738, +244 % |

`too_slow_percent` and `stalled_percent` were 0.0 in all. No other machine type was
measured.

Only two of these rows were used to calibrate; the other values are what follows
from them. **Error range:** the speed is right within about 5 % for the benchmark
that a profile was made with. For other code expect -40 % to +50 %, and up to
several times too fast when the code is limited by memory bandwidth.

Sources of the Pi 5 results:

1. 7-Zip and memcpy: sbc-bench, Raspberry Pi 5 B at 2400 MHz, kernel 6.6, run of
   2025-01-09, <https://github.com/ThomasKaiser/sbc-bench/blob/master/results/8-NK.txt>.
   Other published single-thread results are 3108 (CNX Software, 2023-11-05,
   <https://www.cnx-software.com/2023/11/05/raspberry-pi-5-review-raspberry-pi-os-bookworm-benchmarks-power-consumption/>)
   and 3196 (sbc-bench, kernel 6.1), so the target itself is uncertain by about 6 %.
   sbc-bench measured memcpy with tinymembench, here it is a similar program.
2. Linpack 100, double precision, unrolled, GCC 12: Roy Longbottom, run of
   2023-09-28, <http://www.roylongbottom.org.uk/Raspberry%20Pi%205%20%20Benchmarks%20and%20Stress%20Tests.htm>.
   A single source. His program derives from the one used here, netlib's
   `linpackc.new`; his compiler options are not published there, here `-O3`.

## Latency

`cyclictest`, priority 95, 4 threads, interval 997 us, 10 s, with every virtual CPU
kept busy (see below). Largest value of the four CPUs, in microseconds, on the `virt`
machine.

| Limit | Nothing else running | With `stress-ng` |
| --- | --- | --- |
| off | 27 | 110 |
| `int`, 500 us | 273 | 262 |
| `fp`, 500 us | 344 | 353 |
| `fp`, `--period 200` | 136 | not measured |
| `fp`, `--period 100` | 118 | not measured |

The `raspi-cm5` machine, with `nohlt` and the Mac at a load average of 50, is worse at
its worst. The cause is not known; it may be that the emulated devices share one lock,
and that macOS stops the thread that holds it.

| Limit | Average | Largest |
| --- | --- | --- |
| off, without `nohlt` | 900 to 1100 | 16600 |
| off | 10 to 13 | 7500 to 9000 |
| `fp`, 500 us | 137 | 1000 to 1900 |
| `fp`, `--period 100` | 41 | 900 to 2800 |

A deadline of a millisecond that is missed there may be the Mac's doing: repeat the
test on a Mac that has nothing else to do.

1. **The hold itself is a stall** of `(1 - share) * period`: 340 us for `fp`. A real
   Pi 5 is slower all the time and has no such bursts. A program with a deadline
   near the period fails here earlier than on a Pi. Audio packets of 1 ms are
   fine with 500 us; for 125 us packets use `--period 100`.
2. Shorter periods cost accuracy: Linpack with `fp` gave 4297 to 4303 (+4 %) at
   200 us and 4447 to 4457 (+8 %) at 100 us.
3. An interval that is a multiple of the period hides the hold from `cyclictest`.
4. **A sleeping virtual CPU wakes up late**, 0.2 to 0.6 ms, because macOS groups its
   timers. Boot the guest with `nohlt`, as `rpi5-lab --mode fast` does, or keep one
   idle-class loop per CPU, as in the first table:
   `chrt -i 0 sh -c 'while :; do :; done'`. Either keeps four cores of the Mac busy.
5. Without the fixed priority, a loaded Mac stalled virtual CPUs for up to 90 ms;
   with it, at the same load, the maximum without a limit was 20 us.

## What it does not reproduce

1. Memory: the caches are larger and the bandwidth is several times that of a Pi 5.
2. The ratio between kinds of code: one share cannot fit integer, floating point
   and threads together.
3. Pipeline behaviour, instruction timing, heat and clock throttling of the Pi.
4. The real interrupt path, and the speed of real devices.

A count of channels that passes with `fp` and `--period 500` is a prudent estimate
for floating point work inside the caches. It is optimistic for work that goes
through large buffers. Confirm the limit on a real board.
