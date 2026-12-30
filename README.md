# rpi5_machine

A QEMU machine model for the **Raspberry Pi 5 Model B** (Broadcom BCM2712),
maintained as an out-of-tree fork of a pinned upstream QEMU release.

Its purpose is to be the emulated Raspberry Pi 5 that
[seLe4n](https://github.com/hatter6822/seLe4n), a microkernel whose
first hardware target is the Pi 5, boots on, and more generally to run
the Pi 5's own boot chain, bare-metal code and Raspberry Pi OS without
the hardware.

This is a fork of
[swva-technologies/rpi5_machine](https://github.com/swva-technologies/rpi5_machine).
It adds a Compute Module 5 with its PTP clocks and the RP1's PIO, instruments
for the pins and the network, hardware acceleration with a speed limit, and
`rpi5-lab`, which runs a program in the machine from a script or a CI job.
[docs/CM5.md](docs/CM5.md) says how, what is reproduced, what is not, and what is
assumed.

**Runs at the Pi 5's speed.** By definition, the machine runs its guest at
the speed of a Raspberry Pi 5, and imitates the board as closely as it can,
in speed as in everything else. Building may go as fast as the host does;
running may not. What runs faster than the board is a shortcoming of the
model, listed in [the speed's limits](#emulated-or-virtualized-where-each-one-runs),
and `cpu-speed=host`, or `rpi5-boot --sd-speed host`, is an exception that
has to be asked for. `rpi5-boot` holds the cores (on a Mac's own) and the
SD card to the board's speed; the network is not held, and on a Mac it
has measured below the board's gigabit.

**Out-of-tree, not for upstream.** The model is not submitted to QEMU.
QEMU's code-provenance policy (`docs/devel/code-provenance.rst`)
declines contributions that include or derive from AI-generated
content, and most of this repository was written with an AI assistant
(Claude). The model still follows QEMU's coding conventions, which keep
it readable to QEMU developers and cheap to rebase onto new releases.

**Not yet validated on hardware.** The tests check the model against its
sources and against itself, not against a Raspberry Pi 5; the values
still to be measured are listed in [docs/PLAN.md](docs/PLAN.md),
section 10.

```
$ make setup build guest
$ build/qemu-system-aarch64 -M raspi5b -nographic -kernel tests/guest/build/hello.elf
raspi5b: core 0 up at EL2, MPIDR 0x0000000081000000, CNTFRQ 54000000 Hz
raspi5b: PSCI 1.1
raspi5b: core 1 online, MPIDR 0x0000000081000100
raspi5b: core 2 online, MPIDR 0x0000000081000200
raspi5b: core 3 online, MPIDR 0x0000000081000300
raspi5b: PSCI SYSTEM_OFF
```

## Status

Milestones M1 (bare-metal and microkernel bring-up), M2 (the Pi's own
boot chain: TF-A, U-Boot and UEFI run unmodified), M3 (Raspberry Pi OS
Lite boots from an SD card to its login prompt), M4 (PCI Express, with an
NVMe root file system), M5 (RP1, with Ethernet, USB and the 40-pin header)
and M6 (fuzzing, save and restore, record/replay, both steppings) are done.

| Area | State |
| --- | --- |
| 4 × Cortex-A76, `MPIDR.Aff1` = core with `MPIDR.MT` set, 54 MHz generic timer | done |
| GIC-400 (GICv2 + virtualization extensions, 5 priority bits), timer/maintenance PPIs | done |
| UART10 (PL011 debug UART) | done |
| UARTA, the Bluetooth radio's 16550 (the radio is not modelled), as the second serial port | done |
| System timer (1 MHz counter, four comparators) | done |
| Watchdog and reset status (PM block) | done |
| RNG200 random number generator | done |
| The AVS monitor's temperature sensor, which Linux's thermal driver reads, set with `-global bcm2711-avs-monitor.temperature=` or `qom-set` | done |
| Broadcom L2 interrupt controllers (7, both register layouts) | done |
| BCM2712 GPIO blocks (GIO: 32 + 22 lines, AON: 17 + 6), edge and level interrupts, and their pin controllers, which keep the functions and pulls software selects | done |
| The HDMI ports' DDC I2C controllers, with a monitor's EDID on HDMI0's bus | done |
| The board's power button, which `system_powerdown` presses, and its ACT LED, whose changes are trace events | done |
| SD hosts (SDIO1 with the SD card slot, SDIO2) with SDMA and ADMA2: `-drive if=sd` inserts a card, which the monitor can change and eject at run time, with the slot's card-detect line on GIO AON 5 | done |
| The Raspberry Pi 4's SD host in QEMU's own `raspi4b`: `-drive if=sd` with ADMA2 and SDR50, registers that take 32-bit accesses only and lose a write that comes too soon, and the firmware's GPIO expander, which switches the slot | done |
| System reset (PSCI, watchdog, monitor) and power-off | done |
| Firmware boot contract: EL2 entry, PSCI over SMC (`secure=off`); guest-owned EL3 (`secure=on`) | done |
| Firmware loaded with `-bios` (`secure=on`) the way the Pi's firmware loads it: TF-A's `rpi5` BL31 runs the bare-metal suite on its own PSCI and boots Linux, directly or through U-Boot; the EDK2 port draws its boot menu on the firmware's framebuffer and reaches the UEFI shell | done |
| Complete BCM2712 memory map, unmodelled blocks logged with `-d unimp` | done |
| Built-in device tree when no `-dtb` is given, with the RP1 as mainline Linux describes it, validated against the Linux bindings | done |
| The firmware's device-tree changes, made anew for each boot: model and serial number, the command line it builds, `/chosen` with the boot's reset status, partition, count and tryboot, the power supply and seeds, the CMA pool and the bootloader configuration | done |
| Bare-metal test suite (59 tests: interrupts, timers and SGIs on every core, PSCI, resets, mailbox, the firmware's clocks, real-time clock and framebuffer, a tryboot, RNG, the SoC's temperature, UART, L2 interrupt controllers, GPIO interrupts, the SD card's master boot record, Secure/Non-secure GIC groups, a guest's stage-2 aborts, VMIDs, timers, traps and virtual interrupts, the Virtualization Host Extensions, the A76's MPIDR and IMPDEF registers) on 1–4 cores, EL2 and EL3 | done |
| Linux: stock Raspberry Pi OS kernel mounts its root file system from an SD card, on the built-in device tree or `bcm2712-rpi-5-b.dtb`, started directly or by U-Boot from the card | smoke-tested |
| SD card images booted as a Pi 5's firmware boots them (`scripts/rpi5-boot`): `config.txt` with its filters, the kernel, device tree, overlays and parameters (applied with the firmware's own code, `dtmerge`), initramfs and command line it names, the card read again at each reboot with what the reboot left (tryboot, the boot count, the partition asked for) | done: Raspberry Pi OS Lite (2026-09-15 and 2026-12-24, trixie) boots to its login prompt, and `reboot` and `poweroff` work (by hand); smoke-tested in CI with Raspberry Pi OS's kernel, overlays and boot files |
| VideoCore mailbox and firmware property channel: BCM283x tag set, board and firmware identity, and the Pi 5's own answers: its clocks (cpufreq), power domains, reboot flags (tryboot), real-time clock (`hwclock`) and the SoC's temperature (`GET_TEMPERATURE`), and `vcgencmd`'s text commands for them (`measure_temp`, `measure_clock`, `get_config`, `get_throttled`, `version`); the framebuffer, the machine's display, within the VideoCore's 4 MiB | done |
| Both steppings of the BCM2712: C1, and D0 with `-machine soc-stepping=d0` | done |
| Snapshots, migration, and record/replay with one core: the suite and Linux go on through dozens of moves from one QEMU to the next, and recorded runs replay bit for bit | done |
| System DMA controller | deferred: no modelled device uses it yet ([docs/PLAN.md](docs/PLAN.md), WS5.2) |
| PCIe root complexes: the three root ports as a Pi 5 C1 shows them, with PERST# and bridge resets, configuration access, outbound and inbound windows, INTx, the root complex's own MSI target and the MIPs that turn MSIs into SPIs; devices on `pcie1.0`, the external connector, work under Linux: an NVMe root file system and an `igb` network card behind a switch are tested; `pcie2-preinit=on` starts PCIe2 as the firmware leaves it with `pciex4_reset=0`, which `scripts/rpi5-boot` follows | done (M4) |
| RP1: its PCI function as a Pi 5 shows it, with the peripheral window, the interrupt lines behind MSI-X and the shared SRAM; its clocks, its 54 GPIOs with interrupts (the 40-pin header's can be driven from the monitor), its six UARTs, from the third serial port on; its seven I²C controllers, for `-device ...,bus=rp1-i2c1`; its SPI masters, for `-device ...,bus=rp1-spi0`; its ADC, whose temperature and voltages the monitor sets; its PWMs, one of which drives the fan; its SD hosts, for `-device sd-card,bus=rp1-sdio0`; its DMA controller, which serves the SPI and I²S controllers; its three I²S controllers, which play and record with `-audio`; its Ethernet, for `-nic`; and its two USB controllers, for `-device usb-...`; tested with the Raspberry Pi kernel's drivers on the firmware's device tree, UART0 as the console and a USB drive as the root file system, and with mainline Linux's on the built-in one | done (M5) |
| Compute Module 5 (`-M raspi-cm5`): the BCM54210PE with its IEEE 1588 clock, time stamps and SYNC_OUT pin, and its known faults | done, partly on assumptions ([docs/CM5.md](docs/CM5.md)) |
| The IEEE 1588 unit of the RP1's Ethernet MAC, and the RP1's PIO behind its firmware (`/dev/pio0`) | done, without DMA to the PIO |
| Instruments: a pulse source, a recorder and a wire for pins, a PTP grandmaster, an impairment and a recorder for the network | done |
| RP1's other peripherals (analogue audio, video), … | see [docs/PLAN.md](docs/PLAN.md) |

## Repository layout

```
qemu/          upstream QEMU, pinned as a git submodule (v11.2.0)
rpi-utils/     the Raspberry Pi utilities, pinned as a git submodule, for
               dtmerge, the firmware's overlay code
overlay/       new files, laid out exactly as in the QEMU tree
  hw/arm/bcm2712.c              BCM2712 SoC
  hw/arm/raspi5b.c              Raspberry Pi 5 Model B board
  hw/arm/raspi5b_fdt.c          its device tree
  hw/arm/raspi5b_speed.c        holds a Mac's cores to a Pi 5's speed (hvf)
  include/hw/arm/bcm2712.h
  tests/functional/aarch64/test_raspi5b.py
  tests/qtest/bcm2711-emmc2-test.c
  tests/qtest/raspi5b-test.c
  tests/qtest/rp1-test.c
  tests/qtest/rp1-dma-test.c
  tests/qtest/raspi5b-test-util.h
  docs/system/arm/raspi5b.rst
  hw/misc/bcm2711_rng200.c      RNG200 random number generator
  hw/misc/bcm2711_avs_monitor.c AVS monitor temperature sensor
  hw/intc/brcmstb_l2_intc.c     Broadcom L2 interrupt controller
  hw/gpio/brcmstb_gpio.c        Broadcom GPIO controller
  hw/gpio/brcmstb_pinctrl.c     Broadcom pin controller
  hw/i2c/brcmstb_i2c.c          Broadcom BSC I2C controller
  hw/intc/bcm2712_mip.c         MSIs to SPIs (MIP)
  hw/misc/brcmstb_reset.c       Broadcom reset controllers
  hw/pci-host/brcmstb_pcie.c    Broadcom PCIe root complex
  hw/sd/bcm2711_emmc2.c         BCM2711 SD host controller (raspi4b)
  hw/sd/bcm2712_sdhci.c         BCM2712 SD host controller
  hw/misc/bcm2712_property.c    Raspberry Pi 5 firmware property interface
  hw/misc/rp1.c                 RP1 south bridge
  hw/misc/rp1_fdt.c             RP1's nodes in the built-in device tree
  hw/misc/rp1_clocks.c          RP1 clocks
  hw/misc/rp1_adc.c             RP1 ADC and temperature sensor
  hw/misc/rp1_pwm.c             RP1 PWM
  hw/sd/rp1_sdio.c              RP1 SD host and its clock generator
  hw/gpio/rp1_gpio.c            RP1 GPIO
  hw/ssi/dw_apb_ssi.c           DesignWare SPI controller (RP1)
  hw/dma/dw_axi_dmac.c          DesignWare DMA controller (RP1)
  hw/audio/designware_i2s.c     DesignWare I2S controller (RP1)
  hw/misc/rp1_pio.c             RP1 PIO: the state machines
  hw/misc/rp1_firmware.c        the RP1's firmware, as the PIO's driver sees it
  hw/misc/pin_tools.c           pulse source, recorder and wire for pins
  hw/misc/instruments.c         what the instruments have in common
  hw/net/bcm54210pe.c           Ethernet PHY of the Compute Module 5
  hw/net/gem_phy.c              what the Ethernet MAC's driver may choose of a PHY
  hw/net/cadence_gem_tsu.c      time stamp unit of the RP1's Ethernet MAC
  hw/net/ptp_model.c            clocks for both
  hw/net/ptp_message.c          PTP messages, for these and what follows
  hw/net/ptp_master.c           PTP master for a guest's network
  hw/net/ptp_recorder.c         recorder of its PTP messages
  hw/net/net_impair.c           loss, duplication, reordering and delay
  hw/net/wire_time.c            when a frame left, between two machines
  hw/net/net_tap.c              where these four touch the cable
patches/       changes to existing QEMU files (git format-patch series)
scripts/       qemu-tree: applies the overlay and patches, creates/refreshes
               patches; firmware: builds the pinned firmware the firmware
               tests boot; rpi5-boot: boots an SD card image as a Pi 5's
               firmware does; rpi5-lab: runs a program in a simulated Pi;
               qtest-loop: repeats board tests
image/         a small Linux for the board, to put an application in, which
               scripts/rpi5-image builds (image/README.md)
speed/         an earlier limit to the speed of a Pi 5, for -accel hvf
examples/      scenarios for rpi5-lab
tests/guest/   bare-metal runtime, smoke guest and test suite, and a Linux
               /init for the rpi5-boot tests (clang + lld, no GCC)
tests/smoke/   end-to-end tests that boot the guests
tests/os/      checks that run in Raspberry Pi OS, by hand
tests/image/   boots that Linux
tests/configs/ QEMU device configurations for test builds
docs/          plan, development guide, hardware reference
```

The overlay is **symlinked** into `qemu/`, so you can edit either copy; the
patches are applied to the submodule's work tree, which `.gitmodules` marks
`ignore = dirty`. See [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md).

## Building

Requirements: the usual QEMU build dependencies (a C compiler, Python 3 with
`venv`, ninja, GLib, pixman, libfdt), plus clang and lld for the test guests,
`dtc`/`fdtget`/`fdtput` and the libfdt library for `scripts/rpi5-boot` and
the device-tree tests,
and mtools, which `scripts/rpi5-boot` reads SD card images with; `make
lint` needs shellcheck and ruff. libslirp is optional (on a Mac the
first build fetches it if it is not there): with it the machine's
Ethernet reaches the host's network without setup (`-nic user`, the default).
On Debian/Ubuntu:

```
$ sudo apt install build-essential python3-venv ninja-build \
      libglib2.0-dev libpixman-1-dev libfdt-dev clang lld device-tree-compiler \
      mtools libslirp-dev
```

On a Mac, with Homebrew:

```
$ brew install ninja pkgconf glib pixman dtc libslirp lld mtools
$ export CPATH="$(brew --prefix)/include" LIBRARY_PATH="$(brew --prefix)/lib"
```

`make build DTMERGE=` does without libfdt and leaves out `dtmerge`, which
only `scripts/rpi5-boot` needs.

| Command | Effect |
| --- | --- |
| `make setup` | fetch the pinned QEMU and Raspberry Pi utilities, and apply the overlay |
| `make build` | configure (aarch64-softmmu only) and build `build/qemu-system-aarch64`, and `build/dtmerge` |
| `make check` | run the `raspi5b` and `rp1` qtests, the bare-metal smoke tests and the `rpi5-boot` tests |
| `make check-minimal` | configure a QEMU whose only board is `raspi5b` (in `build-minimal/`) and check that Kconfig resolves it without the other Raspberry Pi boards |
| `make check-dt` | validate the built-in device tree against the Linux bindings, fetched into `build-dt-schema/` the first time (needs `pip install dtschema` and network access) |
| `make check-firmware` | boot real firmware with `-bios`: TF-A, U-Boot and a small mainline Linux kernel, built at pinned releases into `build-firmware/` the first time, with the EDK2 port and a Raspberry Pi OS kernel fetched there, and boot them from an SD card too; boot the kernel with `rpi5-boot` through a Raspberry Pi OS-style first boot; boot the kernel from an NVMe drive behind a PCIe switch, with an `igb` network card beside it, and both kernels from a USB drive on the RP1 (needs `gcc-aarch64-linux-gnu`, U-Boot's and Linux's host-tool dependencies `bc bison flex libssl-dev libgnutls28-dev`, `mkfs.ext4`, and network access) |
| `make check-functional` | boot Raspberry Pi OS's kernel to a shell from an initramfs, an SD card and an NVMe drive, and with the RP1's Ethernet, and UEFI firmware to its shell, as QEMU's functional test runner does (needs network access the first time) |
| `make fuzz` | fuzz the SoC's devices, PCIe with an NVMe drive, and each kind of the RP1's peripherals for `FUZZ_TIME` (60) seconds with QEMU's generic fuzzer, built with ASan and UBSan in `build-fuzz/` (needs clang with its `libclang-rt-*-dev`) |
| `make lint` | shellcheck the shell scripts and ruff the Python ones |
| `make status` | show overlay/patch state and any unmanaged edits in `qemu/` |
| `make unapply` | return `qemu/` to the pristine pinned commit |

## Using the machine

```
qemu-system-aarch64 -M raspi5b[,secure=on][,serial=N][,builtin-dtb=off] \
    [,kernel-address=ADDR][,dtb-address=ADDR][,dtb-end=ADDR] \
    [-smp 1-4] [-m 1G|2G|4G|8G|16G] \
    -kernel <Image|payload.elf> [-dtb bcm2712-rpi-5-b.dtb] [-append ...]
qemu-system-aarch64 -M raspi5b,secure=on[,kernel-address=ADDR] \
    [,dtb-address=ADDR][,dtb-end=ADDR] -bios bl31.bin \
    [-kernel <Image|payload.elf>] [-dtb ...] [-initrd ...] [-append ...]
```

By default the guest enters at **EL2** and QEMU provides **PSCI over SMC**,
matching the contract of the Pi 5 firmware and its resident TF-A BL31: the
kernel, initrd and device tree go where the firmware puts them (the
`kernel_address`, `device_tree_address` and `device_tree_end` of
`config.txt` are `kernel-address`, `dtb-address` and `dtb-end`), and a
stub at address 0 enters the kernel with the tree in `x0`, as the
firmware's own armstub does. With `secure=on`, EL3 and the GIC Security
Extensions are exposed and every core starts at the image entry point,
loaded as QEMU loads it. With `secure=on` and `-bios`, the machine
loads that firmware at address 0 as the Pi's firmware loads its armstub,
places the kernel, initrd and device tree as the firmware does and tells
the armstub where they are; TF-A then provides PSCI and enters the kernel
at EL2. Full details, including device-tree handling, are in [the machine
documentation](overlay/docs/system/arm/raspi5b.rst).

### Emulated or virtualized: where each one runs

The devices are the same models either way; what changes is what runs the
guest's instructions.

| Host | Emulated (TCG, the default) | Virtualized |
| --- | --- | --- |
| Linux, x86 or Arm, a cloud machine or container included | yes; what CI runs | no: KVM is not supported |
| Apple silicon Mac | yes | yes, with `-accel hvf`, if its hypervisor offers 40-bit addresses |
| Intel Mac | not tried | no: its cores do not run Arm code |

**Emulated**, QEMU translates every instruction. It is slower, but it is the
reference: the Cortex-A76, EL2 and EL3, `secure=on` and record/replay are
there, and the tests run on it. Use it for firmware, hypervisors, microkernels
such as seLe4n, and automatic tests.

**Virtualized**, the Mac's own cores run the guest. Use it to work in an
operating system such as Raspberry Pi OS:

```
$ build/qemu-system-aarch64 -M raspi5b -accel hvf ...
$ build/qemu-system-aarch64 -M raspi5b,cpu-speed=host -accel hvf ...
$ scripts/rpi5-boot raspios-lite.img -- -m 4G -accel hvf
```

The first command times the Mac at start-up and holds its cores to about a
Pi 5's speed; the second lets them run at full speed; the third boots an SD
card image (see below) at a Pi 5's speed. In all of them the guest starts at
EL1, without EL2 or EL3, and sees the Mac's CPU in place of the Cortex-A76.

The speed is close for integer code on one core only: several cores, floating
point and memory run faster than on a Pi 5 (the figures are in
[docs/PLAN.md](docs/PLAN.md), row P40). Do not use it to predict how long a
program takes on a Pi 5. [The machine
documentation](overlay/docs/system/arm/raspi5b.rst) has the other limits,
among them that bare-metal code may need changes to run this way.

The Mac's hypervisor must offer addresses of 40 bits, which depends on the
Mac and on its macOS: this was tried on an M5 Max with macOS 27, and a base
M1 is reported to offer 36. The machine says so and stops if they are too
few.

**KVM**, Linux's counterpart of hvf, would need an Arm host that offers
`/dev/kvm`: an x86 server cannot run Arm code with it, and cloud virtual
machines and containers often do not offer it. The machine would also need
work: starting the guest at EL1 as with hvf, a GICv2 on hosts that only
have a GICv3, and the speed measurement, which is written for macOS.

### A machine to work in

```
$ make setup vm
```

This builds QEMU, makes `vm/card.img` from the latest Raspberry Pi OS Lite
(downloaded from raspberrypi.com and checked against the SHA-256 published
beside it) and boots it. The first boot sets the card up: the user `pi`, whom
the serial console logs in by itself and who has no password and needs none
for `sudo`, SPI, and a HiFiBerry DAC on the 40-pin header for the sound. The
machine has 4 GiB of memory, a 4 GiB card and the host's network. `sudo
poweroff` in it ends it.

`make vm` starts the same card again. It never makes a card over one that is
there: for a newer Raspberry Pi OS, name another directory (`make vm
VM_DIR=...`). Nothing here removes `vm/`. `scripts/rpi5-vm --help` has the
rest, such as an image already downloaded (`--image`) and QEMU's own options.

On a Mac it is virtualized and plays its sound. Virtualization needs an Apple
silicon Mac with macOS 14.5 or later whose hypervisor offers 40-bit addresses,
and a QEMU built with the SDK of macOS 15.2 or later; without any of these
the script says so and emulates the machine, which is slower.

A Mac without Homebrew's `dtc` and `mtools` gets them built in `build-tools/`
(`make tools`). The other build requirements above (a compiler, Python, ninja,
pkg-config, GLib, pixman) still have to be there, and on Linux libslirp if the
machine is to have a network. The first build and `make vm` need the
network.

### Booting an SD card image

`scripts/rpi5-boot` boots a Raspberry Pi OS image as a Pi 5 boots its card,
without the closed firmware: it reads the card's boot partition with
mtools, evaluates `config.txt` for a Pi 5, applies the overlays and
parameters it names to the device tree as the firmware does, and runs QEMU
with the card in the SD slot and the kernel, tree, initramfs and command
line it chose. When the guest reboots, it reads the card again and starts
QEMU again, as the Pi reads its card at every boot, with what the reboot
left: the tryboot flag (`reboot "0 tryboot"`, for updates through
`tryboot.txt` or `autoboot.txt`'s A/B partitions), the boot count, and
the partition the watchdog's reset status asks for.

```
$ xz -dk raspios-lite.img.xz
$ truncate -s 8G raspios-lite.img
$ scripts/rpi5-boot raspios-lite.img -- -m 8G
```

Raspberry Pi OS Lite comes without a user. To log in on the serial
console, give the card one before its first boot, as Raspberry Pi's
headless setup does: a `userconf.txt` on the boot partition, holding the
name, a colon and the password's hash, which mtools writes at the
partition's offset (`START` below is its first sector, as `fdisk -l`
shows it). The first boot grows the root file system to the card and
trims it, which takes a few minutes.

```
$ echo "pi:$(openssl passwd -6)" > userconf.txt
$ MTOOLS_SKIP_CHECK=1 mcopy -i raspios-lite.img@@$((START * 512)) userconf.txt ::
```

The image is the card, which the guest writes to; QEMU's SD card needs a
raw image whose size is a power of two up to 2 GiB, or a multiple of
512 KiB above. `--print` writes the files for one boot and prints the QEMU
command instead of running it, `--root` and `--append` change the command
line, and anything after `--` goes to QEMU; `scripts/rpi5-boot --help` has
the rest. It runs this checkout's `build/qemu-system-aarch64`, or the QEMU
that `QEMU` or `--qemu` names, and prepares the device tree (overlays,
parameters, and what the firmware does to every tree) with this
checkout's `build/dtmerge`, or the one `DTMERGE` or `--dtmerge` names
(which must be no older than the pinned one, whose security fixes
matter here: it reads what is on the card).

## Documentation

* [docs/PLAN.md](docs/PLAN.md): the implementation workstreams, and the
  provisional values and deferred work (its section 10)
* [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md): workflow, conventions, tests
* [docs/architecture/ARCHITECTURE.md](docs/architecture/ARCHITECTURE.md): how
  the repository is built, its components and main flows
* [docs/hardware/bcm2712.md](docs/hardware/bcm2712.md): memory map, interrupts, boot flow

## License

GPL-2.0-or-later, the license of QEMU itself; see [LICENSE](LICENSE). Every
source file carries an SPDX identifier.
