# Sources the model is compared against

`fetch.sh` downloads them again (and the PDFs git ignores).

| File | What | Licence | In git |
| --- | --- | --- | --- |
| `rp1-peripherals.pdf` | RP1 registers | CC BY-ND 4.0, Raspberry Pi Ltd | yes |
| `rp2040-datasheet.pdf` | earlier versions of the RP1's UART, I²C, SSI and ADC | CC BY-ND 4.0 | yes |
| `cm5-datasheet.pdf` | Compute Module 5 | CC BY-ND 4.0 | yes |
| `bcm2711-peripherals.pdf` | Raspberry Pi 4's SoC | Raspberry Pi Ltd / Broadcom | no |
| `raspberry-pi-5-*.pdf` | product brief, drawing | Raspberry Pi Ltd | no |
| `linux/` | device trees, headers and drivers, `rpi-6.18.y` at fetch time | GPL-2.0 (see each file) | yes |

There is no public register datasheet for the BCM2712, and no public
register test program for it or the RP1. Not copied here: the Arm
[Cortex-A76 TRM](https://developer.arm.com/documentation/100798) and
[GIC-400 TRM](https://developer.arm.com/documentation/ddi0471).
