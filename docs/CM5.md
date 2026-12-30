# The Compute Module 5, its clocks, and rpi5-lab

`-M raspi-cm5` is a Raspberry Pi Compute Module 5 Lite on its IO Board: the
`raspi5b` machine with the Ethernet PHY of the module, a BCM54210PE, which has
IEEE 1588 (PTP) hardware. With it come the hardware clock of the RP1's Ethernet
MAC and the RP1's programmable I/O (PIO), which a Raspberry Pi 5 has too;
instruments for the pins and the network; and `scripts/rpi5-lab`, which runs a
program in it from a shell or a CI job and brings back what it did.

The unmodified kernel of Raspberry Pi OS finds two PTP hardware clocks
(`/dev/ptp0`, the PHY's, and `/dev/ptp1`, the MAC's), the pin `SYNC_OUT` and
`/dev/pio0`.

1. [Running a program](#1-running-a-program)
2. [Two modes](#2-two-modes)
3. [Scenario files](#3-scenario-files)
4. [Instruments](#4-instruments)
5. [From another repository's CI](#5-from-another-repositorys-ci)
6. [How exact the clocks are, and what that costs](#6-how-exact-the-clocks-are-and-what-that-costs)
7. [What is reproduced](#7-what-is-reproduced)
8. [What is not](#8-what-is-not)
9. [Assumptions](#9-assumptions)

## 1. Running a program

It needs what the [README](../README.md#building) lists, with libslirp (the
shell goes through it) and mtools, an `ssh` client and Python 3.11; and an image
of Raspberry Pi OS (64-bit, Lite) of 2025-11 or later, decompressed. Older ones
have no cloud-init, which `prepare` sets the login up with.

```
$ make setup build
$ scripts/rpi5-lab prepare pis/one raspios-lite.img   # a folder is a Pi
$ scripts/rpi5-lab start pis/one --mode fast --network host
$ scripts/rpi5-lab run pis/one 'sudo apt-get update; sudo apt-get install -y linuxptp'
$ scripts/rpi5-lab stop pis/one

$ scripts/rpi5-lab clone pis/one pis/two              # for each test, the same start
$ scripts/rpi5-lab start pis/two \
      --device pulse-source,id=gps,pin=SYNC_OUT,error-ppt=100000 \
      --device pin-recorder,pins=SYNC_OUT,file=$PWD/pins.txt
$ scripts/rpi5-lab push pis/two my-program .
$ scripts/rpi5-lab run pis/two ./my-program --option  # its output, its exit code
$ scripts/rpi5-lab set pis/two gps.enabled false      # while it runs
$ scripts/rpi5-lab get pis/two gps.sent
$ scripts/rpi5-lab link pis/two down                  # the Ethernet cable
$ scripts/rpi5-lab pull pis/two result.txt .
$ scripts/rpi5-lab kill pis/two                       # cuts the power; stop shuts down
```

`rpi5-lab --help` lists the commands and `rpi5-lab start --help` the options.
What comes after DIR in `run` is all the command's; `run --timeout SECONDS DIR`
ends it, in the guest too. In the folder, `console.log` is the serial console, and
`card.img` the SD card, which keeps what the guest wrote. The machine that is on
holds a lock on `machine.lock`, and `start` leaves none on that did not answer.

The exit code of `run` and `test` is the command's, or one of these:

| Exit code | |
| --- | --- |
| 123 | a power cut of the test ended the command, and it was not run again |
| 124 | it did not end in time, and was ended; or a power cut of the test was still to come |
| 125 | an error of `rpi5-lab`: a wrong option or scenario, a missing file or tool, a machine that did not come up or that ended by itself, a `setup` that failed. Also a test whose command passed, but not at the speed asked for |
| 130 | interrupted, with Ctrl-C |

The guest has two network interfaces: `eth0`, the board's, whose cable goes
where `--network` says, and `usb0`, for the shell and nothing else. `prepare`
switches the guest's network time client off, because a clock stepped from
outside spoils a test: the guest's clock starts at the host's time, and goes on by
the machine's.

Without `rpi5-lab`, `scripts/rpi5-boot --board cm5 IMAGE -- QEMU-ARGS` boots a
card on the machine, and QEMU's own options do the rest.

## 2. Two modes

| | `--mode exact` (default) | `--mode fast` |
| --- | --- | --- |
| Who runs the guest | QEMU's translator (TCG), which counts instructions | the host's processor: Hypervisor.framework on a Mac with Apple silicon, KVM on an Arm host with Linux |
| Guest's time | follows from the instructions: one is 1 ns, and idle time ends exactly when it should | the host's, with the host's delays |
| For | clocks, pins, time stamps, whether a program is correct | how much work fits: load tests |
| Not for | how fast a program is | clocks and pins: an edge is tens of microseconds to milliseconds off |
| Boot to the shell | 1 to 3 minutes | 20 seconds |
| Hosts | any | with an Arm processor |

In the fast mode the SD card moves data at a Pi 5 card's speed, unless
`--sd-speed host` says otherwise. In the exact mode it moves at the host's: the
limit waits on the host's clock, which is not the guest's.

It is one machine and one card in both. What a mode cannot give is refused
(`--speed` in the exact one, the fast one on a host of another architecture) or
warned of (instruments that tell the time, in the fast one).

On a Mac, `--speed` limits the processor to that of a Raspberry Pi 5, after
`rpi5-lab calibrate` once per Mac: `fp` for signal processing and for several
threads, `int` for integer code of one thread, or a share such as `0.2`, which
is also how to play a hot Pi that throttles. For packets every 125 us add
`--period 100`. The limit has its own, and they are wide: a benchmark that a
profile was made with is right within 5 %, other code runs between 40 % slower
and 50 % faster than on a Pi, memory is several times too fast, and each hold of
the processors is a stall of up to 340 us that a Pi does not have.
[speed/README.md](../speed/README.md) has the figures.

KVM has not been tried.

## 3. Scenario files

`rpi5-lab test DIR SCENARIO` switches the Pi in DIR on, runs a program, makes
things happen meanwhile, switches it off and leaves all there is to know in a new
folder (`--results`, or `DIR/results-N`). [examples/](../examples) has three. The
file is TOML:

```toml
[machine]
mode = "exact"          # --mode on the command line overrides it
board = "cm5"           # or "pi5"; and memory, speed, period, sd_speed, shift, append,
                        # qemu_args (a list), boot_timeout: as start's options
[network]
eth0 = "none"           # as start's --network; and mac, as its --mac

[[device]]              # an instrument, with its properties
type = "ptp-master"
id = "gm"
error-ppt = 5000000

[push]                  # local path, from the scenario's folder = remote path
"my-program" = "."

[run]
setup = ["chmod +x my-program"]        # before the clock of the events starts
command = "./my-program"
timeout = 600                          # of the host's seconds
again_after_power_cut = true           # run the command again (default: false)

[[event]]
at = 10                                # seconds after the command began
set = "gm.step-ns"                     # a property of an instrument
value = 1000

[[event]]
at = 12
link = "down"                          # or "up"

[[event]]
at = 15
command = "sudo systemctl restart x"   # in the guest, beside the program

[[event]]
at = 20                                # needs stress-ng in the guest
load = { cpu = 4, memory = "512M", disk = 1, seconds = 30 }

[[event]]
at = 30
speed = 0.2                            # fast mode on a Mac

[[event]]
at = 40
power = "cut"                          # and on again after 3 s
off = 3

[collect]
files = ["/home/pi/result.txt"]
[collect.commands]
"clock.txt" = "sudo phc_ctl /dev/ptp0 get"
```

The file is checked before the machine is switched on. An event has one action:
two at one time are two events. Events go by the guest's clock on a CM5, and by
the host's on the plain Pi 5 and after a power cut. The time that the machine is
off and boots again counts neither for them nor for the timeout. An event comes
when `rpi5-lab` gets to it, some hundredths of a second late; `result.json` has
when it did. Those after the command's end do not come, but for a power cut. After
one, recordings go to files of their own (`pins-2.txt`), as the machine's time
starts again.

| File | What is in it |
| --- | --- |
| `command.out`, `command.err` | what the program printed |
| `result.json` | `ended`, how the program did (`exit`, `timeout`, `power cut`, or nothing if it never ran to its end), and its `exit_code`; `events`, when each happened; `speed_limits`, each limit there was and whether the host held it; `errors`, what else went wrong |
| `pins.txt`, `ptp.txt` | what the recorders wrote; with two of a type, each file has its device's id, or its `file` |
| `events.out` | what the events' commands printed |
| `dmesg.txt`, `journal.txt` | the kernel's log and the services', with ALSA's xruns if the kernel reports them |
| `counters.txt` | the interfaces', the sockets' and the protocols' counts of what was dropped |

A file of `[collect]` that is not there, a recorder that could not write and a
machine that did not shut down do not change the exit code: they are in `errors`.
So are the events that did not happen. A speed limit does, as the program ran at
another speed than was asked. It is judged by the time of the command alone: it held
if no more than 1 % of the periods were too slow and no more than 1 % stalled, and no
more than 2 % of any one second were either ([speed/README.md](../speed/README.md)).

## 4. Instruments

They are QEMU devices the guest cannot see but by what they do to a pin or the
cable. `-device NAME,help` lists the properties. Those marked * can be changed
with `rpi5-lab set` while the machine runs, or QEMU's `qom-set`; times are in
nanoseconds of the machine's time, and errors in parts in 10^12 (`ppt`: 1 ppb is
1000).

1. `pulse-source,pin=P`: pulses into a pin, `GPIO0` to `GPIO53` or `SYNC_OUT`.
   `period` (1 s), `width` (100000), `offset` of the first (1 s), `error-ppt`*,
   `wander-ppt` (a random walk of the frequency, of that deviation over a second),
   `jitter`, `missing-ppm`, `enabled`*, `seed`. `sent` counts.
2. `pin-recorder,file=F`: a line for each edge, `<ns> <pin> <level>`, of the
   `pins` (separated by colons; all of the header and `SYNC_OUT`).
3. `pin-wire,from=P,to=Q`: Q has the level of P.
4. `ptp-master,netdev=cable`: a grandmaster. `domain`, `transport` (`udp4` or
   `l2`), `vlan`, `mac`, `ip`, `priority1`, `priority2`, `clock-class`,
   `clock-accuracy`, `time-source`, `minor-version`, `one-step`, `log-sync`,
   `log-announce`, `log-delay-req`, `time` and `time-ns` (of TAI, at power-on),
   `error-ppt`*, `wander-ppt`, `seed`, `step-ns`* (its clock jumps by that),
   `enabled`*. It has no best master algorithm: it sends whatever else there is,
   which is how a test makes two in one domain. End-to-end delay only.
5. `net-impair,netdev=cable`: `direction` (`to-guest`, `from-guest`, `both`),
   `loss-ppm`*, `duplicate-ppm`*, `reorder-ppm`* and `reorder-delay`*, `delay`*,
   `jitter`*, `limit`* (frames under way), `seed`. It counts `passed`, `lost`,
   `overrun`, `duplicated` and `reordered`.
6. `ptp-recorder,netdev=cable,file=F`: a line for each PTP message, `<ns>
   to-guest|from-guest <type> <domain> <port identity> <sequence> <correction>
   <time stamp>`, with the grandmaster and priorities of an Announce. `ask=on`
   makes it a client that asks the guest's master for its time, so that the
   file has the four time stamps of an exchange.
7. `wire-time,netdev=cable`: for two Pis on one cable, in the fast mode (section
   6). What a `net-impair` does to a frame counts in its time stamps.

The two recorders have a property `failed`, true once their file cannot be
written to; a recording ends there, and QEMU says so in `console.log`.

Masters are at the far end of the cable; the others follow in the order of the
command line, the last the nearest to the guest. `vlan` makes a master one of
that network; two domains on one port are two masters.

The PHY and the PIO have properties too, for `-global`: the error of the PHY's
crystal is `bcm54210pe.clock-error-ppt` (also `/machine/phy.clock-error-ppt` for
`set`), that of the MAC's clock `cadence_gem.tsu-error-ppt` (also
`/machine/rp1/gem.tsu-error-ppt`) and that of the PIO's
`rp1-pio.clock-error-ppt`. `/machine/phy.clock-time`,
`/machine/rp1/gem.tsu-time` and a master's `clock-time` read the machine's time
and the clock's at one moment, so a test can compare two clocks without asking
the guest.

## 5. From another repository's CI

Clone a tag of this repository, never a branch, and build it once; the folder
and the prepared card can be cached under the tag's name. Nothing of it is linked
with what is tested.

```
git clone --depth 1 --branch TAG --recurse-submodules --shallow-submodules URL sim
make -C sim setup build
sim/scripts/rpi5-lab prepare pi raspios-lite.img
sim/scripts/rpi5-lab start pi --network host     # install the packages, once
sim/scripts/rpi5-lab run pi 'sudo apt-get update; sudo apt-get install -y linuxptp'
sim/scripts/rpi5-lab stop pi
sim/scripts/rpi5-lab test pi my-scenario.toml --results out   # its exit code
```

GitHub's Linux runners for x86-64 can only run the exact mode. Check the image's
SHA-256 against the one Raspberry Pi publishes.

## 6. How exact the clocks are, and what that costs

1. **The machine's time** has a resolution of 1 ns in both modes. In the exact
   one it is `-icount shift=0,sleep=on,lead=10000000 -rtc clock=vm`: an
   instruction takes 1 ns, for one core at a time, so the four together do 10^9
   instructions per second of guest time, a fraction of what a Pi does. A
   program needs more guest time than on a Pi, not less.
2. **Idle time** ends at the nanosecond of the next timer. QEMU's plain
   `sleep=on` ends it when the host's timer comes, 50 us to milliseconds late,
   which made one read of the PHY's clock take 36 ms; with `lead` (patch 0067)
   it takes 2.65 to 2.72 ms, and 2.27 ms were measured on a board.
3. **The PTP clocks and the pins** do not add up errors. A clock is a function of
   the machine's time and of its settings, exact to 2^-64 of a tick of its
   oscillator, and events carry the time they should have, so that a time stamp
   does not depend on when QEMU got to it. What a program reads is what the
   part's registers can tell: 1 ns in the PHY's framesyncs, with the counter's
   steps of 8 ns only in its frequency.
4. **Repeatable** are runs in which nothing comes from outside: two boots of
   copies of one card, with `--no-wait -- -seed 1 -rtc base=2026-01-01T00:00:00`,
   had the same 425 lines of kernel log with the same microseconds, on a busy
   host. The date is otherwise the host's, a reset of the machine takes effect
   when the host gets to it, and `rpi5-lab` logs in from outside, which arrives
   when it arrives: `start` without `--no-wait` tries to from the first second,
   and two such boots differ before the login. What the instruments do depends on
   none of these.
5. **The cost.** On an Apple M5 Max with other work, Raspberry Pi OS boots to the
   shell in one to three minutes in the exact mode, 20 s in the fast one. An
   idle guest keeps up with real time; one that works falls behind, and a pulse
   source of 3 MHz slows the machine down some ten times while it is on.
6. **In the fast mode** a pin's edge and a frame have the time QEMU got to them,
   and a timer is late by 10 us on average and by milliseconds at worst. PTP
   clocks work there and are not to be trusted.

Two Pis on one cable, in the fast mode, can tell each other when a frame left by
the host's clock, with a `wire-time` on each. Without it a delay of the host
counts as one of the cable, and `ptp4l` is hundreds of microseconds off; with it,
tens of nanoseconds. In the exact mode each has a time of its own, so that this is
refused there.

```
$ cable=dgram,local.type=inet,local.host=127.0.0.1,remote.type=inet,remote.host=127.0.0.1
$ scripts/rpi5-lab start pis/one --mode fast --mac 02:00:00:00:00:01 \
      --network $cable,local.port=23101,remote.port=23102 --device wire-time,netdev=cable
$ scripts/rpi5-lab start pis/two --mode fast --mac 02:00:00:00:00:02 \
      --network $cable,local.port=23102,remote.port=23101 --device wire-time,netdev=cable
```

## 7. What is reproduced

*Tested* is by the qtests, against values from the sources named in each file.
*Seen* is on the unmodified kernel 6.18 and tools of Raspberry Pi OS.

1. **The PHY's clock** (tested, seen): its registers as Linux's driver uses them,
   frequency by the NCO, time by a load at the next framesync; read by a framesync
   and the heartbeat time stamp; each access at the speed of its MDIO bus.
2. **SYNC_OUT as an input** (tested, seen): `ts2phc` follows pulses 100 ppb fast,
   with a jitter of 2 ns, within 10 ns. **As an output** (tested, seen): one pulse
   and trains, at the clock's time; `testptp -p 1000000000` gave edges exactly a
   second apart.
3. **Time stamps in the PHY** (tested, seen): of what is sent, in a store Linux
   polls, and of what is received, written into the message. `ptp4l` follows a
   master 5 ppm fast within a nanosecond or two.
4. **The clock of the MAC** (tested, seen): the GEM's timer, its comparison, the
   registers and interrupts for PTP events and the time stamps in descriptors.
   Linux 6.18 lets a program choose between the two:
   `ethtool --set-hwtimestamp-cfg eth0 index 1 qualifier precise` for the MAC's,
   with which `ptp4l` right over Ethernet stays within 3 ns.
5. **The PIO** (tested, seen): programs made with Raspberry Pi's `libpio` run in
   four state machines, each instruction at its own 5 ns cycle.
   [examples/pio-divider.c](../examples/pio-divider.c) divides a clock of 326 ns
   by 64: its edges are 10430 or 10435 ns apart, 10432 on average.

The faults of the real parts, for programs to live with:

| Fault | Here |
| --- | --- |
| PTP 2.1 (`minorVersionPTP` 1), which linuxptp 4 sends by default, gets no time stamp from the PHY | yes: `ptp4l` stops with a time-out for its transmit time stamp until `ptp_minor_version 0` |
| Peer-to-peer delay does not work with Linux's driver, which has the PHY write the time a Pdelay_Resp leaves over the time its request came | yes: between two of them, `ptp4l` with `delay_mechanism P2P` finds a delay of 0.87 ms where there are 0.23 us, and does not settle |
| One heartbeat time stamp for all: an edge that is not read before the next is lost, and nothing tells | yes |
| Reading the clock loses an edge that comes meanwhile, or is taken for one | yes |
| No interrupt for an edge: Linux polls, and the program hears up to a quarter of a second late | yes |
| Without a carrier the clock stands still: reads and edges give the same stale time, no pulse comes out, and after the outage it is behind by that long | yes (`bcm54210pe.clock-needs-link=off` to try without) |
| Slow MDIO: 2.08 MHz, 31 us a frame, two or three of them per register | yes |
| Latencies are not compensated: a message received has its time stamp 265 ns late, so a client is 132 ns off | yes (`ingress-latency`, `egress-latency`) |
| A step of the clock is late by the time it takes to set it | yes, from the bus's speed |
| A time stamp in a message over UDP takes the checksum away, over IPv6 too | yes |

## 8. What is not

1. **Sound.** The RP1's I2S and its DMA are not modelled, so the board's audio
   HATs do not work. The kernel's `snd-dummy` and `snd-aloop` stand in for a
   sound card, without its clock.
2. **DMA to the PIO's FIFOs** (`pio_sm_config_xfer`), `OUT_STICKY` and the
   bypass of the input synchronisers.
3. **Time on the wire.** A frame passes the MAC, the PHY and the cable at one
   moment, whatever its length; the link comes up at once.
4. **A peer that measures the delay.** `ptp-master` answers no Pdelay_Req: for the
   peer-to-peer mechanism, join two Pis with a cable (section 6).
5. **PTP in VLANs**, IPv4 packets with options and IPv6 ones with extension
   headers get no time stamps, from either clock. The real parts' behaviour was
   not looked into.
6. **SYNC_IN**, which the module does not bring out.
7. **The speed of a Pi** in the exact mode, and its caches, memory and heat in
   any. `vcgencmd` never tells of throttling.
8. **What a power cut does to a card.** The guest's file system sees it, and a
   file that was not synced loses its end, but all that the guest wrote is on the
   card, in its order.
9. **A virtio network card**: the Raspberry Pi kernel has no driver for one. The
   RP1's own Ethernet passed 67 MB/s in the fast mode; a real one's limit is 118.
10. **Moving a machine** with instruments, or recording and replaying it. On a Mac,
    the replay of any of these machines stops at its first reset.

## 9. Assumptions

There is no public datasheet of the BCM54210PE. The sources are Linux's driver,
[the notes of a reverse engineering of it](https://github.com/jclark/bcm54210pe-ptp-re)
and [an article on its limitations](https://satpulse.net/2026/11/29/limitations-in-the-ptp-support-on-the-raspberry-pi-cm4-cm5.html).
What they do not say, and what the RP1's documentation does not, is assumed. If a
program depends on one of these, try it on a board.

**The PHY** (PLAN.md P44; a name in brackets is a property):

1. All of the 265 ns that were measured are on reception [`ingress-latency`], none
   on transmission [`egress-latency` 0].
2. The 40 ns measured between a pin and the clock are 32 ns for an input
   [`sync-in-latency`] and 8 ns for an output [`sync-out-latency`].
3. The store of transmit time stamps has 8 entries [`tx-timestamps`]; when it is
   full, the new one is lost.
4. The heartbeat time stamp stays until the driver ends reading it, and an edge
   that comes while it is read is lost. A framesync captures the clock before it
   loads a new time.
5. The frequency, and which one of two is used, are loaded with the time.
6. A soft reset of the PHY resets the clock too. The clock runs whatever the
   global mode. Without a carrier it stands still, as the sources say; that it can
   be set all the same, to go on from there, is assumed.
7. The interval of a train of pulses is in units of 8 ns, and its two modes are
   one. A first pulse whose time has passed waits for the 48 bits of the
   comparison to come round. A pulse whose time has come still gets out if the
   settings change in the 8 ns before its edge.
8. Messages are timed by the clock that Linux sets, also for the correction
   field. Which of the received messages get a time stamp follows the driver's
   settings.
9. The other sources of a framesync have no effect.

**The MAC's unit** (P43):

10. The comparison is of the upper 22 bits of the nanoseconds, and fires once.
11. It times PTP messages of any minor version; in the mode for events, the
    general messages (an Announce, a Follow_Up) get no time stamp.

**The PIO** (P45) and the RP1's **firmware** (P46):

12. An output changes with the cycle of its instruction, and an input is seen two
    cycles after. The fractional divider rounds down to a cycle.
13. A request does what the Pico SDK's function of the same name does, takes 10 us
    [`rp1-firmware.latency`], and answers Linux's error codes. The firmware's
    version is 0.
14. Selecting a function for a pin clears its overrides and enables its input.

QEMU's own device tree (without `-dtb`, which `rpi5-boot` gives) has no node for
the PIO or the PHY's clock: use the firmware's.
