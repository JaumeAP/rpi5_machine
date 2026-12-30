# Register stress

`make check-registers` (needs `pdfplumber`) extracts the register tables of
the datasheets in `docs/datasheets/` and drives the RP1's registers through
qtest: reset values, fixed, walking and 1000 random patterns, and the XOR,
set and clear aliases. The report is `build/regstress/report.json`.

It compares the model with documents, not with a Raspberry Pi 5.

## Results

902 registers, 1869980 writes, 200 registers differ.

| Block (source) | Registers | Differ | Why |
| --- | --- | --- | --- |
| `PADS_BANK0`, `TICKS`, `DMA_TICK`, `PCIE_CFG`, `ETH_CFG` (RP1) | 176 | 0 | |
| `IO_BANK0` (RP1) | 66 | 28 | `GPIOn_STATUS` shows the pin's level after a reset: depends on the pin |
| `PWM` (RP1) | 50 | 2 | `INTR` reads `0x14` after a reset: raw status of an empty FIFO, see below |
| `UART` (RP2040) | 132 | 0 | |
| `I2C` (RP2040) | 273 | 84 | see below |
| `SSI` (RP2040) | 196 | 84 | see below |
| `ADC` (RP2040) | 9 | 2 | see below |

What is left of PWM, ADC, I2C and SSI is not changed: the model does what
the datasheet's text says, the RP2040's value is not the RP1's, or nothing
says what the RP1's is.

| Difference | Why it stays |
| --- | --- |
| PWM `INTR` | `FIFO_EMPTY`: the FIFO is empty. `DREQ_ACTIVE`: the FIFO's level, 0, is at most `THRESHOLD`, 0, whatever `DREQ_EN` says (`FIFO_CTRL`). The table shows 0 for both |
| ADC `FCS` | `EMPTY`: the FIFO is empty; the table shows 0 |
| ADC `CS` | a write with `START_ONCE` converts, and round robin then moves `AINSEL` on |
| `IC_COMP_VERSION`, `SSI_VERSION_ID` | the RP1 datasheet's later versions |
| `IC_RX_TL`, `IC_TX_TL`, `TXFTLR`, `RXFTLR`, `DMATDLR`, `DMARDLR`, `IC_DMA_TDLR`, `IC_DMA_RDLR`, `SER` | follow the RP1's FIFO depth and chip selects |
| `IC_ENABLE` | `ABORT` is cleared by the hardware |
| `CTRLR0`, `BAUDR`, `DR0` | `DFS` gives way to `DFS_32`, `BAUDR` is even, `DR0` is a FIFO |
| `SR`, `IMR` | the reset values of the IP, which the RP2040's table shows as 0 |
| `IC_*_SCL_?CNT`, `IC_FS_SPKLEN`, `IC_COMP_PARAM_1`, `SPI_CTRLR0` reset | chosen where the RP1 was synthesized: unverified, to measure |

Not covered: registers no table describes (`SYS_RIO`, clocks, SDIO, USB,
Ethernet MAC) and the BCM2712, which has no register datasheet; `make fuzz`
stresses those for crashes only.
