# Register stress

`make check-registers` (needs `pdfplumber`) extracts the register tables of
the datasheets in `docs/datasheets/` and drives the RP1's registers through
qtest: reset values, fixed, walking and 1000 random patterns, and the XOR,
set and clear aliases. The report is `build/regstress/report.json`.

It compares the model with documents, not with a Raspberry Pi 5.

## Results

902 registers, 1869980 writes, 298 registers differ.

| Block (source) | Registers | Differ | Why |
| --- | --- | --- | --- |
| `PADS_BANK0`, `TICKS`, `DMA_TICK`, `PCIE_CFG`, `ETH_CFG` (RP1) | 176 | 0 | |
| `IO_BANK0` (RP1) | 66 | 28 | `GPIOn_STATUS` shows the pin's level after a reset: depends on the pin |
| `PWM` (RP1) | 50 | 2 | `INTR` reads `0x14` after a reset: raw status, open |
| `UART` (RP2040) | 132 | 42 | QEMU's `pl011` keeps reserved bits; `PERIPHID2` is `0x14`, r1p5 is `0x34`: open |
| `I2C` (RP2040) | 273 | 133 | QEMU's `designware-i2c` has no slave, DMA or `COMP_PARAM_1`, keeps reserved bits; some differences are the IP's version: open |
| `SSI` (RP2040) | 196 | 91 | partly the RP1's configuration (version, FIFO depth), partly unmodelled registers: open |
| `ADC` (RP2040) | 9 | 2 | open |

Not covered: registers no table describes (`SYS_RIO`, clocks, SDIO, USB,
Ethernet MAC) and the BCM2712, which has no register datasheet; `make fuzz`
stresses those for crashes only.
