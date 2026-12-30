# Architecture

This document describes how the repository is built. It does not judge the
design. Paths are relative to the repository root.

It was written from the files in this repository only. The `qemu/` and
`rpi-utils/` submodules were not checked out, so statements about upstream
QEMU behaviour rest on how this repository uses it, or on its patches.

## 1. Purpose

A QEMU machine, `raspi5b`, that models the Raspberry Pi 5 Model B (BCM2712
and its RP1 south bridge). It runs bare-metal code, firmware (TF-A, U-Boot,
EDK2) and Linux. Its first stated user is the seLe4n microkernel
(`README.md`). It is an out-of-tree fork of a pinned QEMU release, not
prepared for upstream (`docs/PLAN.md`, introduction).

The guest's code is emulated (TCG, the reference) or, on an Apple silicon
Mac, runs on the host's cores (`-accel hvf`).

The same repository also changes QEMU's `raspi4b` (SD card on EMMC2,
`patches/0059-*`, `overlay/hw/sd/bcm2711_emmc2.c`).

## 2. Context

```mermaid
flowchart LR
    user[Developer or CI] -- make, QEMU command line, monitor --> repo[This repository]
    repo -- git submodule --> qemu[(upstream QEMU, pinned)]
    repo -- git submodule --> utils[(raspberrypi/utils: dtmerge)]
    repo -- fetch pinned or hash-checked files --> fw[TF-A, U-Boot, Linux, EDK2, Pi firmware releases]
    repo -- clone bindings --> linux[torvalds/linux]
    user -- SD card image --> repo
    repo -- runs --> guest[Guest software]
```

| External input | Used by | On failure |
| --- | --- | --- |
| `qemu/`, `rpi-utils/` submodules | `make setup` | `scripts/qemu-tree` stops if `qemu/` is not checked out (`check_tree`) |
| Firmware and kernels | `scripts/firmware` | pinned by tag and commit, or SHA-256 |
| Device-tree bindings | `Makefile` (`check-dt`) | refuses a non-empty directory it did not create |
| Raspberry Pi OS image | `scripts/rpi5-vm` | SHA-256 published beside it |
| dtc and mtools sources (macOS) | `scripts/host-tools` | pinned commit and SHA-256 |
| mtools, libfdt, `fdtput` | `scripts/rpi5-boot` | raises `BootError`, exit status 1 |
| Guest images for functional tests | `overlay/tests/functional/aarch64/test_raspi5b.py` | downloaded by QEMU's test runner |

## 3. Components

### 3.1 How the source reaches QEMU

```mermaid
flowchart LR
    overlay[overlay/: new files] -- relative symlinks --> tree[qemu/ work tree]
    patches[patches/: format-patch series] -- git apply in name order --> tree
    tree -- configure and ninja --> bin[build/qemu-system-aarch64]
    utils[rpi-utils/dtmerge] -- cc --> dtm[build/dtmerge]
    tree -- record of applied revisions --> rec[submodule git dir: qemu-tree/applied]
```

* `scripts/qemu-tree` implements `apply`, `unapply`, `status`, `new` and
  `refresh`. The record of applied revisions, not `patches/`, says what the
  tree holds, so a changed patch is reverted before the new one is applied.
* New code is a new file in `overlay/`. Edits to QEMU files are patches. A
  patch adds the build glue (`meson.build`, `Kconfig`, `trace-events`).
* `Makefile` runs `apply` before configure, as an order-only prerequisite.

The series (60 files) has four kinds of change:

| Kind | Examples |
| --- | --- |
| Glue for overlay files | `0009`, `0014`–`0016`, `0030`–`0034`, `0038`, `0045` |
| Changes to shared QEMU models | BCM283x systimer, watchdog, property, framebuffer (`0002`–`0008`, `0024`–`0029`, `0058`); GIC, SD/SDHCI, GEM, xHCI, DesignWare I2C |
| Changes to core code | `target/arm` (`0011`–`0013`, `0037`, `0050`, `0053`); `system/physmem.c` for fuzzing (`0046`) |
| Kconfig split | `0001`: one symbol per BCM283x model, so `raspi5b` builds without `CONFIG_RASPI` |

### 3.2 Runtime components

```mermaid
flowchart TB
    subgraph machine[raspi5b machine: raspi5b.c]
        soc[BCM2712 SoC: bcm2712.c]
        rp1[RP1 PCI device: rp1.c]
        board[Board wiring: LEDs, button, SD card, EDID, boot loading, device tree edits]
    end
    board -- qdev properties and GPIO lines --> soc
    board -- creates, plugs into PCIe2 secondary bus --> rp1
    soc -- MMIO, config cycles --> rp1
    rp1 -- DMA and MSI-X through PCIe2 inbound windows --> soc
```

**Board** (`overlay/hw/arm/raspi5b.c`; its device tree in `raspi5b_fdt.c`).
Creates the SoC and RP1 as siblings under the machine
(`raspi5b_machine_init`). Owns RAM, boot loading, the
machine options, the board revision and the device-tree changes. It reaches
into SoC state directly: it writes the MAC address into
`soc.property`, reads and writes `soc.pm.rsts` and
`soc.property.reboot_flags`, and takes the bus from `soc.pcie[2].root`.

**SoC** (`overlay/hw/arm/bcm2712.c`, `overlay/include/hw/arm/bcm2712.h`).
Creates and wires the CPUs, GIC-400, L2 interrupt controllers, GPIO and pin
controllers, DDC I2C, SD hosts, reset controller, PCIe root complexes, MIPs,
system timer, PM/watchdog, RNG, AVS monitor, mailbox, property interface,
framebuffer, OTP and two UARTs. `bcm2712_memmap` is the one table of
addresses, used both for mapping and for the built-in device tree. Stepping
differences (C1, D0) are in `bcm2712_steppings`. Every unmodelled block gets
an `unimplemented-device` placeholder, with two catch-all windows below.

**Speed limiter** (`overlay/hw/arm/raspi5b_speed.c`). Only with hvf and
`cpu-speed=pi5`: `raspi5b_speed_start` times a load on the host, then a thread
looks at each vCPU every millisecond and queues a busy wait on one that is
ahead of a Pi 5. Its state is not migrated. On other hosts it is empty.

**RP1** (`overlay/hw/misc/rp1.c`). A PCIe endpoint: BAR0 MSI-X, BAR1
peripheral window, BAR2 SRAM. It has its own `rp1` bus with clocks, GPIO,
six PL011s, I2C, SPI, I2S, a DMA controller, ADC, PWM, SDIO, a Cadence GEM
and two DWC3 USB controllers. Peripheral interrupt lines feed `rp1_update_vector`, which
raises MSI-X. Bus masters see an `rp1.dma` address space: PCI memory below
512 GiB and the SRAM at `0xc020000000`; the DMA controller sees the
peripherals too, at `0xc040000000`. `overlay/hw/misc/rp1_fdt.c` writes
its device-tree nodes. The RP1's block offsets, interrupts and SPI
controllers are in `overlay/include/hw/misc/rp1_map.h`, which `rp1_fdt.c` and
the board also use; a new RP1 block goes there, not in `bcm2712_memmap`.

**Device models** are one file each under `overlay/hw/<subsystem>/`.

| Models | Origin |
| --- | --- |
| `brcmstb_{l2_intc,gpio,pinctrl,i2c,reset,pcie}`, `bcm2712_{mip,sdhci,property}`, `bcm2711_{rng200,avs_monitor,emmc2}` | new, in `overlay/` |
| `rp1*`, `dw_apb_ssi`, `dw_axi_dmac`, `designware_i2s`, `cadence_gem_tsu` | new, in `overlay/` |
| PL011, 16550, GIC, SDHCI, GEM, DWC3, DesignWare I2C, BCM283x systimer/PM/mbox/FB/OTP | QEMU's, some patched |

`bcm2712-property` is a subclass of QEMU's `bcm2835-property`. The hook
`answer_tag`, added by `patches/0026-*`, lets it answer Pi 5 tags before the
parent does.

**Host tool** (`scripts/rpi5-boot`). Does the bootloader's job outside QEMU:
reads the card's FAT partition with mtools, evaluates `config.txt`, applies
overlays with `dtmerge`, and starts QEMU. It talks to QEMU over QMP on a
socket pair.

**Test guests** (`tests/guest/`). A freestanding runtime, a hello guest, a
suite of 59 tests, a reboot guest and Linux `/init` programs.

## 4. Data and state

There is no database. State lives in device structs in the running QEMU, in
the SD card image, and in build directories.

| Data | Owner (writer) | Survives reset | Notes |
| --- | --- | --- | --- |
| Guest RAM | guest, loaders in `raspi5b.c` | yes (ROM blobs are copied again) | |
| Reset status `PM_RSTS` | `bcm2835_powermgt` | yes | board overrides it for the first boot |
| Reboot flags | `bcm2712-property` | until `raspi5b_bootloader` takes them | copied into `/chosen/bootloader/tryboot` |
| Boot count | `Raspi5bMachineState` | yes, migrated | |
| RTC time, alarm | `bcm2712-property` | yes, in a run; no across an `rpi5-boot` reboot | starts from QEMU's `-rtc` |
| Clock rates, power domains | `bcm2712-property` | no | storage only; no device depends on the domains |
| Device tree | built by `bcm2712_fdt_populate`, `raspi5b_fdt_*`, `rp1_fdt_populate`, or `-dtb` | copy restored each reset, then patched in place | |
| SD card image | guest; `rpi5-boot` reads it between boots | persistent | the only persistent guest data |
| Applied patch revisions | `scripts/qemu-tree` | persistent | in the `qemu/` git directory |

Devices with state carry a `VMStateDescription`, so snapshots, migration and
record/replay work (tested with one core, `README.md`).

The hardware memory map exists in two forms: `bcm2712_memmap` in the code,
and prose in `docs/hardware/bcm2712.md`. The code is what runs.

## 5. Entry points

| Entry point | Where |
| --- | --- |
| `-M raspi5b,...` options: `secure`, `soc-stepping`, `builtin-dtb`, `pcie2-preinit`, `dtb-address`, `dtb-end`, `kernel-address`, `serial`, `cpu-speed`, `cpu-speed-ratio`, `boot-partition`, `reset-status`, `reboot-flags`, `boot-count` | `raspi5b_machine_class_init` |
| Device types instantiated by the machine | `DEFINE_TYPES` in each model |
| `scripts/rpi5-vm`, `scripts/host-tools`, `scripts/rpi5-boot`, `scripts/qemu-tree`, `scripts/firmware` | `scripts/` |
| `make` targets | `Makefile` (`make help`) |
| CI jobs `build-and-test`, `macos`, `fuzz` | `.github/workflows/ci.yml` |

## 6. Key flows

### 6.1 Boot

`raspi5b_machine_init` picks one of three paths.

```mermaid
sequenceDiagram
    participant Q as QEMU
    participant B as raspi5b.c
    participant S as BCM2712
    participant G as Guest
    Q->>B: machine init
    B->>B: validate options and RAM size
    B->>S: set properties, realize
    B->>S: realize RP1 on PCIe2, wire GPIO
    alt -bios (needs secure=on)
        B->>B: load armstub at 0, kernel, initrd, tree
        B->>B: write tree and kernel addresses into armstub header
        G->>G: all cores start at EL3 in the armstub
    else secure=off (default)
        B->>B: load kernel, initrd, tree, built-in stub at 0
        G->>G: core 0 enters kernel at EL2, others wait for PSCI CPU_ON
    else secure=on without -bios
        B->>Q: arm_load_kernel()
    end
```

1. Option checks exit with a message: RAM must be 1, 2, 4, 8 or 16 GiB;
   `-bios` needs `secure=on`; address options have range and alignment limits.
2. In the first two paths, `raspi5b_load_as_firmware` places the images.
   Overlap or growth past the VideoCore's memory (`0x3fc00000`) exits with an
   error.
3. The tree is the built-in one (`raspi5b_get_dtb`) or `-dtb`. Both then pass
   through `raspi5b_modify_dtb`: identity, command line, `/chosen`, memory,
   absent CPUs, and `status = "disabled"` on the compatibles in
   `raspi5b_unmodelled_compatibles`.
4. With hvf the CPU type is `host` and core 0 enters at EL1; `secure=on`, and
   so `-bios`, is refused.
5. On each reset `raspi5b_bootloader` increments the boot count, takes the
   reboot flags and patches the tree in memory. It returns without patching
   if there is no tree.

### 6.2 SD card boot and reboot with `rpi5-boot`

```mermaid
sequenceDiagram
    participant R as rpi5-boot
    participant C as SD image
    participant D as dtmerge
    participant Q as QEMU
    loop until power-off
        R->>C: read autoboot.txt, config.txt or tryboot.txt, kernel, tree
        R->>D: apply overlays and parameters
        R->>Q: start with -S and QMP, then cont
        Q-->>R: SHUTDOWN event (guest-reset)
        R->>Q: qom-get reset-status, reboot-flags, boot-count
        R->>Q: quit
    end
```

1. `boot_loop` calls `prepare`, `write_files`, `qemu_command`, `run_qemu`.
2. The three values read back become machine options of the next QEMU
   (`Reset.machine_options`). This is the contract between the script and
   `raspi5b.c`.
3. Failures: a bad image or missing tool raises `BootError` (status 1). If
   QEMU does not report the reset state, the next boot is treated as a
   power-on. QEMU exits with its parent (`exit-with-parent=on`).

### 6.3 Firmware property request

```mermaid
sequenceDiagram
    participant G as Guest
    participant M as bcm2835-mbox
    participant P as bcm2712-property
    participant A as AVS monitor
    G->>M: write buffer address, channel 8
    M->>P: deliver
    P->>G: read tag buffer through vc_bus (first GiB only)
    P->>A: GET_TEMPERATURE
    P->>G: write answer
    M-->>G: reply and interrupt (SPI 33)
```

A buffer outside the VideoCore's view of memory gets no answer
(`bcm2712.c`, comment above `bcm2712_realize_vc`). Tags the subclass does not
handle fall back to `bcm2835-property`.

### 6.4 Interrupt from an RP1 peripheral

1. A peripheral raises its line into `rp1_set_irq`.
2. `rp1_update_vector` checks `MSIX_CFG` (enable, IACK) and calls
   `msix_notify`.
3. The message goes upstream through a PCIe2 inbound window
   (`brcmstb_pcie.c`) to MIP0 (`bcm2712_mip.c`) or to the root complex's own
   MSI target, whichever address the guest programmed.
4. MIP0 pulses SPI 128 + n into the GIC (`bcm2712_realize_mips`).

PCIe1, the external connector, uses the same path through MIP1, with vectors
8 to 15 only.

## 7. Build, test and operation

| Layer | Location | Command | In CI |
| --- | --- | --- | --- |
| Lint (shellcheck, ruff) | `scripts/`, `tests/` | `make lint` | yes |
| qtests: `raspi5b`, `rp1`, `bcm2711-emmc2` | `overlay/tests/qtest/` | `make check-qtest` | yes |
| Smoke: guests, device tree, `rpi5-boot` | `tests/smoke/` | `make check-smoke` | yes |
| Kconfig with only `raspi5b` (configure only) | `tests/configs/raspi5b-only.mak` | `make check-minimal` | yes |
| Built-in tree against Linux bindings | `tests/smoke/test_dt_schema.py` | `make check-dt` | yes |
| Real firmware and Linux | `tests/smoke/test_firmware.py` | `make check-firmware` | yes |
| QEMU functional runner | `overlay/tests/functional/` | `make check-functional` | yes |
| The hvf accelerator, on a Mac | `tests/smoke/test_hvf.py` | `make check-smoke` | built; run if the runner has hvf |
| Fuzzing, 11 targets, ASan and UBSan | `tests/fuzz/seeds.py`, `patches/0046-*` | `make fuzz` | yes, short run |

CI (`.github/workflows/ci.yml`) runs on pull requests, pushes to `main` and
manual dispatch. There is no release or deployment step: the product is the
locally built binary.

Observation: `-d unimp,guest_errors` for unmodelled blocks, `-trace` for the
models' trace points, `-s -S` for gdb (`docs/DEVELOPMENT.md`).

## 8. Conventions

* One device per file; header under `overlay/include/hw/<subsystem>/`.
* QOM types, configuration through qdev properties, children embedded in the
  parent state.
* Guest errors are logged (`LOG_GUEST_ERROR`, `LOG_UNIMP`), never `abort()`.
* A guessed value is marked `Unverified (PLAN.md Pnn)` and a postponed fix
  `Deferred (PLAN.md Pnn)`; each names a row of `docs/PLAN.md` section 10.
* A new source file needs: the file in `overlay/`, a patch with its build
  glue, a qtest. A new BCM2712 block also needs a `bcm2712_memmap` entry,
  wiring in `bcm2712.c` and a device-tree node.

## 9. Unknowns

* Upstream QEMU sources were not present, so the reused models and whether the
  series applies were not checked. No build or test was run.
* Behaviour on real hardware for every row of `docs/PLAN.md` section 10.
