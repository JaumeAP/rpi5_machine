# RP1 hardware reference

What `overlay/hw/misc/rp1.c` and the models behind it are built from. The
RP1 is the south bridge of a Raspberry Pi 5: it drives the 40-pin header,
the Ethernet MAC and the USB ports, and sits behind PCIe2.

## Sources

| Source | Used for |
| --- | --- |
| [RP1 peripherals datasheet](https://datasheets.raspberrypi.com/rp1/rp1-peripherals.pdf) (build 2023-11-07) | the address map (section 2), the registers it documents, PCIe interrupt logic (section 6) |
| `raspberrypi/linux`, branch `rpi-6.18.y`: `include/dt-bindings/mfd/rp1.h`, `drivers/mfd/rp1.c`, `arch/arm64/boot/dts/broadcom/rp1.dtsi` and the peripherals' drivers | interrupt numbers, the blocks the datasheet leaves out, `SYSINFO` |
| kernel logs of a Pi 5 on the [netdev list](https://lists.openwall.net/netdev/2025/10/31/112) | the Ethernet MAC's revision |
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

## Clocks

`0x01_8000` to `0x02_bfff`: `clocks_main`, `clocks_video`, `pll_sys`,
`pll_audio` and `pll_video`, 16 KiB each. The datasheet names Linux's
`clk-rp1.c` as the reference. A 50 MHz crystal feeds the PLLs, whose
registers are those of an RP2040's PLL with separate primary and secondary
outputs. A clock generator has `CTRL`, `DIV_INT`, `DIV_FRAC` and `SEL`.
The model starts with `clk_sys` at 200 MHz from `pll_sys` and `clk_uart`
at 50 MHz from the crystal (inferred, PLAN.md P31). `clk_i2s`, at
`0x01_80b4`, comes from the crystal or either output of `pll_audio`, and has
no `DIV_FRAC`.

## GPIO

Three blocks of three banks, 16 KiB each: `IO_BANK` at `0x0d_0000`
(function select, overrides, interrupts), `SYS_RIO` at `0x0e_0000`
(output, output enable, input) and `PADS` at `0x0f_0000`. Bank 0 is GPIO
0–27, bank 1 28–33, bank 2 34–53; the datasheet documents bank 0 only.
Function 5 is `SYS_RIO`. The pulls after a reset are taken to be those of
a BCM2711's header: up on 0–8, down on the rest (PLAN.md P32).

A pin's edge events latch in its `STATUS` until `CTRL.IRQRESET`; its level
events follow the pin. Those `CTRL` enables make the pin's interrupt, and
the bank's three destinations (RP1's two processors, the host) each have
an enable, a force and a status register for them.

## UARTs

Six PL011s (r1p5) at `0x03_0000 + n × 0x4000`, clocked by `clk_uart`,
without the atomic aliases.

## I²C

Seven DW_apb_i2c v2.02 at `0x07_0000 + n × 0x4000`, clocked by `clk_sys`,
without the atomic aliases: 32-entry FIFOs, up to fast mode plus, slave
address `0x55`. All but I2C6 reach the DMA controller. The registers are
those of the RP2040 datasheet's section 4.3.17 (the same IP, v2.01). On the
header, I2C1 is GPIO 2 and 3, and I2C0, GPIO 0 and 1, holds a HAT's ID
EEPROM. The slave mode, DMA and SMBus have no model.

## SPI

Nine DW_apb_ssi v4.02a, clocked by `clk_sys`, without the atomic aliases:
SPI0–7 at `0x05_0000 + n × 0x4000` and SPI8 at `0x04_c000`. SPI4 and SPI7 are
slaves; the masters have 4, 3, 2, 2, –, 2, 3, – and 2 chip selects, and SPI0
quad I/O, the others dual. The registers are those of the RP2040 datasheet's
section 4.10 (the same IP, v4.01a). Linux finds out the FIFOs' depth and
whether frames go to 32 bits; the model's 64 and yes are guesses (PLAN.md
P34).

The controller drives a chip select only while it has frames to send, so
Linux drives the pins as GPIOs instead (`cs-gpios`).

## DMA

A DW_axi_dmac v1.02a-lp02 at `0x18_8000`, without the atomic aliases: eight
channels, a 128-bit bus, blocks of up to 2^18 − 1 items, aborts. It moves data
between PCIe, the SRAM and the peripherals, paced by 64 handshake interfaces,
whose numbers Linux has in `include/dt-bindings/mfd/rp1.h`. The databook is
not public: the registers are those of Linux's `dw-axi-dmac`, with the second
layout of `CHx_CFG`, for more than 16 interfaces, and their reset values are
guesses (PLAN.md P41). Of the interfaces, the model connects those of the SPI
masters and of the I²S controllers.

## I²S

Three DW_apb_i2s v1.11a at `0x0a_0000 + n × 0x4000`, without the atomic
aliases, with FIFOs of 16 words of 32 bits and one DMA interface each way.
I²S0 makes the clocks, from `clk_i2s`, and I²S1 takes them, both with four
data lines each way and on the same pins, GPIO 18 and up; I²S2 takes them, has
two lines and is not on the header. The registers are those of Linux's
`dwc-i2s` (PLAN.md P42).

## ADC

At `0x0c_8000`, with the atomic aliases: 12 bits, 500 kS/s, four of the
chip's pins and, on channel 4, a temperature sensor: 0.706 V at 27 °C, less
1.721 mV for each degree more, by Linux's `rp1-adc`. The datasheet has no
registers for it. Those Linux uses are the RP2040's (its datasheet's
section 4.9), so the model takes the rest from there (PLAN.md P35). The
reference is the board's 3.3 V.

## PWM

PWM0 at `0x09_8000` and PWM1 at `0x09_c000`, with the atomic aliases, four
channels each. A write of `SET_UPDATE` puts the channels' enables, `CTRL`,
phases and the common range in force together; a channel's own range and
duty cycle need none. PWM1's channel 3 drives the fan, inverted. RP1's
firmware measures the fan's speed and leaves it in that block's
`CHAN2_PHASE` (`0x3c`), where Linux's `pwm-fan` reads it (`rpm-regmap`).

## SDIO

Two Synopsys DesignWare MSHC v1.70a, SD Host Controller 4.20, at
`0x18_0000` and `0x18_4000`, without the atomic aliases: four data lines,
SDMA, ADMA2 and ADMA3, DDR50 the fastest mode, no command queueing or card
detect. SDIO0 is GPIO 22–27. Each has a configuration block, at `0x0b_0000`
and `0x0b_4000`, with the generator of its card clock from offset 4, which
the datasheet leaves out and Linux's `clk-rp1-sdio.c` defines (PLAN.md P36).

## Without a model

The mailbox at `0x00_8000` leads to the firmware on RP1's own processors:
Linux's `rp1-mailbox` and `rp1-firmware` ask it for the PIO, whose client is
`rp1-pio`. Without that firmware there is nobody to answer, so the machine
disables their nodes. The analogue audio, the video blocks (CSI, DSI, DPI,
VEC) and the PIO have none either.

## Registers without a function

`TICKS`, `DMA_TICK`, `ETH_CFG` and the `PCIE_CFG` registers beyond the
interrupt logic are storage: the datasheet's writable bits and reset values
(`rp1_regfile.h`, written by `tests/regstress/gen_header.py`), and nothing
behind them.

## Ethernet

A Cadence GEM_GXL 1p09 at `0x10_0000`, without the atomic aliases, whose
module ID reads `0x0007_0109`. The datasheet gives its configuration:
RGMII, 64-bit DMA addresses over a 128-bit bus, four address filters,
full store and forward, an IEEE 1588 time stamp unit. It has one
queue: the device tree gives it one interrupt, and Linux's `macb` driver
asks for one for each queue that `DCFG6` shows. The other `DCFG` registers
are QEMU's (PLAN.md P33); of what they tell Linux, that there is no time
stamp unit is known to differ.

The PHY is a Broadcom BCM54213PE (identifier `0x600d_84a2`), at MDIO
address 1. RP1's GPIO 32 resets it, active low.

`eth_cfg` at `0x10_4000` (RGMII status, clock control, the time stamp
unit's count) is documented in section 7.1. No Linux driver uses it, and it
has no model beyond its registers' storage.

## USB

Two Synopsys DWC3 host controllers (v3.30b) at `0x20_0000` and `0x30_0000`,
xHCI with the DWC3's own registers from `0xc100`. Each has a SuperSpeed bus
instance and two USB 2.0 ones for a USB 3.0 socket and a USB 2.0 one, 64
device slots and four interrupters, whose interrupts are RP1's only
edge-triggered ones. There is no device mode.

A DWC3 reads an event ring's segment table as the low half of `ERSTBA` is
written, so a driver writes the high half first or both at once
([linux-usb, June 2024](https://lkml.rescloud.iu.edu/2406.1/01194.html)).

`usbhost0_cfg` and `usbhost1_cfg` at `0x16_0000` and `0x16_4000` have no
model.

The offsets of the peripherals in BAR1 are in [bcm2712.md](bcm2712.md) and,
complete, in `overlay/include/hw/misc/rp1.h` and `overlay/hw/misc/rp1.c`:
the latter's `rp1_unimp[]` table has those without a model.
