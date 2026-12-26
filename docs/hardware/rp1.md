# RP1 hardware reference

What `overlay/hw/misc/rp1.c` and the models behind it are built from. The
RP1 is the south bridge of a Raspberry Pi 5: it drives the 40-pin header,
the Ethernet MAC and the USB ports, and sits behind PCIe2.

## Sources

| Source | Used for |
| --- | --- |
| [RP1 peripherals datasheet](https://datasheets.raspberrypi.com/rp1/rp1-peripherals.pdf) (build 2023-11-07) | the address map (section 2), the registers it documents, PCIe interrupt logic (section 6) |
| `raspberrypi/linux`, branch `rpi-6.18.y`: `include/dt-bindings/mfd/rp1.h`, `drivers/mfd/rp1.c`, `arch/arm64/boot/dts/broadcom/rp1.dtsi` and the peripherals' drivers | interrupt numbers, the blocks the datasheet leaves out, `SYSINFO` |
| `lspci -vvv` of a Pi 5 in `raspberrypi/linux` issue 7046 | configuration space |

## PCI function

`1de4:0001`, revision 2, class `0x0200` (Ethernet), no subsystem IDs.

| BAR | Size | Contents | Where the firmware and Linux put it (PCI) |
| --- | --- | --- | --- |
| 0 | 16 KiB | MSI-X table at `0x0`, PBA at `0x2000` | `0x41_0000` |
| 1 | 4 MiB | the peripheral window | `0x0` |
| 2 | 64 KiB | shared SRAM | `0x40_0000` |

All three are 32-bit, non-prefetchable. PCI address 0 is CPU address
`0x1f_0000_0000`. Bases follow from allocating the largest BAR first; that
the firmware leaves the same ones is inferred (PLAN.md P08).

Capabilities: power management at `0x40`, PCI Express at `0x70`, MSI-X
(61 vectors) at `0xb0`, AER at `0x100`.

## Interrupts

Each of the 61 lines has an `MSIX_CFG` register, `0x10_8008 + 4n` in BAR1:

| Bits | Field | Meaning |
| --- | --- | --- |
| 0 | `ENABLE` | the vector may send messages |
| 1 | `TEST` | raises the interrupt as its source would |
| 2 | `IACK` | write 1: unmask (reads 0) |
| 3 | `IACK_EN` | sending a message masks the vector until `IACK` |
| 14:12 | `TC` | traffic class |
| 18:16 | `FUNC` | function |

A message goes out as the enabled, unmasked interrupt rises. For a level
source software sets `IACK_EN` and acknowledges after servicing it; a line
that is still high then sends another message. `INTSTATL/H`
(`0x10_8108`) show the sources.

| Line | Source | Line | Source |
| --- | --- | --- | --- |
| 0–2 | GPIO banks 0–2 | 30 | USB host 0, controller |
| 3, 4 | audio in, audio out | 31–34 | USB host 0, interrupters 0–3 |
| 5 | PWM0 | 35 | USB host 1, controller |
| 6 | Ethernet | 36–39 | USB host 1, interrupters 0–3 |
| 7–13 | I²C0–6 | 40 | DMA |
| 14–16 | I²S0–2 | 41 | PWM1 |
| 17, 18 | SDIO0, SDIO1 | 42–46 | UART1–5 |
| 19–24 | SPI0–5 | 47, 48 | MIPI0, MIPI1 |
| 25 | UART0 | 49 | video out |
| 26–29 | timer 0–3 | 50, 51 | PIO |

52 is the ADC's FIFO, 53 PCIe outbound, 54–56 SPI6–8, 57 the processors'
"misc" line, 58 the system configuration block (the mailbox), 59 clocks
and 60 VBUS control.

## Atomic aliases

Most APB blocks decode four times, 4 KiB apart: plain, XOR (`+0x1000`),
set (`+0x2000`) and clear (`+0x3000`); the datasheet's table 2 lists which.
Linux reaches the PCIe configuration block's set and clear at `+0x800` and
`+0xc00` instead, which the datasheet does not mention; the model decodes
both (PLAN.md P30).

## Address map seen by RP1's own bus masters

A 40-bit map, datasheet table 1. Ethernet, USB, SDIO and the DMA controller
use it; only the DMA controller reaches the peripherals.

| RP1 address | Contents |
| --- | --- |
| `0x00_0000_0000`, 512 GiB | PCIe outbound, unchanged; RAM starts at `0x10_0000_0000` with the inbound window the firmware and Linux set |
| `0x80_0000_0000`, 256 GiB | PCIe outbound, translated |
| `0xc0_2000_0000`, 64 KiB | shared SRAM |
| `0xc0_4000_0000`, 4 MiB | the peripherals, as in BAR1 |

The offsets of the peripherals in BAR1 are in [bcm2712.md](bcm2712.md) and,
complete, in the `rp1_unimp[]` table of `overlay/hw/misc/rp1.c`.
