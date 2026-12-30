/*
 * Raspberry Pi RP1 map: the offsets of its blocks in BAR1, their interrupt
 * lines, their DMA requests and the SPI controllers. The model (rp1.c), the
 * device tree (rp1_fdt.c) and the board use these, so a change reaches all
 * three.
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_RP1_MAP_H
#define HW_MISC_RP1_MAP_H

#include "qemu/units.h"

/* Datasheet, chapter 6: vectors wired to a source, and MSIX_CFG registers */
#define RP1_NUM_IRQS            61
#define RP1_NUM_MSIX_CFG        64

#define RP1_NUM_UARTS           6
#define RP1_NUM_I2C             7
#define RP1_NUM_SPI             9
#define RP1_NUM_PWM             2
#define RP1_NUM_SDIO            2
#define RP1_NUM_USB             2
#define RP1_NUM_I2S             3

#define RP1_BAR_MSIX            0
#define RP1_BAR_PERIPH          1
#define RP1_BAR_SRAM            2

#define RP1_MSIX_SIZE           (16 * KiB)
#define RP1_PERIPH_SIZE         (4 * MiB)
#define RP1_SRAM_SIZE           (64 * KiB)

/*
 * The blocks' offsets in BAR1, shared by the model and by the device tree
 * (rp1_fdt.c)
 */
#define RP1_BLOCK_SIZE          (16 * KiB)

#define RP1_SYSINFO_BASE        0x000000
#define RP1_SYSCFG_BASE         0x008000
#define RP1_CLOCKS_BASE         0x018000
#define RP1_UART_BASE(n)        (0x030000 + (n) * RP1_BLOCK_SIZE)
/* The SPI slaves, which have no model */
#define RP1_SPI4_BASE           0x060000
#define RP1_SPI7_BASE           0x06c000
#define RP1_I2C_BASE(n)         (0x070000 + (n) * RP1_BLOCK_SIZE)
#define RP1_PWM_BASE(n)         (0x098000 + (n) * RP1_BLOCK_SIZE)
#define RP1_I2S_BASE(n)         (0x0a0000 + (n) * RP1_BLOCK_SIZE)
#define RP1_SDIO_CFG_BASE(n)    (0x0b0000 + (n) * RP1_BLOCK_SIZE)
#define RP1_ADC_BASE            0x0c8000
#define RP1_IO_BANK_BASE        0x0d0000
#define RP1_SYS_RIO_BASE        0x0e0000
#define RP1_PADS_BASE           0x0f0000
#define RP1_ETH_BASE            0x100000
#define RP1_ETH_CFG_BASE        0x104000
#define RP1_PCIE_CFG_BASE       0x108000
#define RP1_DMA_TICK_BASE       0x158000
#define RP1_TICKS_BASE          0x174000
#define RP1_PIO_BASE            0x178000
#define RP1_SDIO_BASE(n)        (0x180000 + (n) * RP1_BLOCK_SIZE)
#define RP1_DMA_BASE            0x188000
#define RP1_USB_BASE(n)         (0x200000 + (n) * MiB)

/* include/dt-bindings/mfd/rp1.h */
enum {
    RP1_INT_IO_BANK0 = 0,
    RP1_INT_PWM0 = 5,
    RP1_INT_ETH,
    RP1_INT_I2C0,
    RP1_INT_I2S0 = 14,
    RP1_INT_SDIO0 = 17,
    RP1_INT_SPI0 = 19,
    RP1_INT_SPI1,
    RP1_INT_SPI2,
    RP1_INT_SPI3,
    RP1_INT_SPI5 = 24,
    RP1_INT_UART0 = 25,
    RP1_INT_USBHOST0_0 = 31,
    RP1_INT_USBHOST1_0 = 36,
    RP1_INT_DMA = 40,
    RP1_INT_PWM1,
    RP1_INT_UART1,
    RP1_INT_PIO_0 = 50,
    RP1_INT_ADC_FIFO = 52,
    RP1_INT_SPI6 = 54,
    RP1_INT_SPI8 = 56,
    RP1_INT_SYSCFG = 58,
};
/* UART0 has RP1_INT_UART0; UARTs 1 to 5 follow RP1_INT_UART1 */
#define RP1_UART_IRQ(n)         ((n) ? RP1_INT_UART1 + (n) - 1 : RP1_INT_UART0)

/*
 * The DMA controller's handshake interface that receives from each I2S and
 * SPI controller, by the same header: the next one transmits
 */
#define RP1_DMA_I2S_RX(n)       (0x1f + 2 * (n))
#define RP1_DMA_SPI0_RX         0x0c
#define RP1_DMA_SPI1_RX         0x0e
#define RP1_DMA_SPI2_RX         0x10
#define RP1_DMA_SPI3_RX         0x12
#define RP1_DMA_SPI5_RX         0x16
#define RP1_DMA_SPI6_RX         0x32
#define RP1_DMA_SPI8_RX         0x36

/* RP1_CLK_ETH_TSU's rate in the Raspberry Pi's device tree */
#define RP1_GEM_TSU_HZ          (50 * 1000 * 1000)

#define RP1_SPI0_NUM_CS         4
#define RP1_SPI1_NUM_CS         3
#define RP1_SPI2_NUM_CS         2
#define RP1_SPI3_NUM_CS         2
#define RP1_SPI5_NUM_CS         2
#define RP1_SPI6_NUM_CS         3
#define RP1_SPI8_NUM_CS         2

/*
 * The SPI controllers, as X(index, base, interrupt, chip selects, DMA
 * receive request), in the order of their addresses, which the device tree
 * keeps. SPI4 and SPI7 are slaves, without a model.
 */
#define RP1_SPI_CONTROLLERS(X)                                               \
    X(8, 0x04c000, RP1_INT_SPI8, RP1_SPI8_NUM_CS, RP1_DMA_SPI8_RX)           \
    X(0, 0x050000, RP1_INT_SPI0, RP1_SPI0_NUM_CS, RP1_DMA_SPI0_RX)           \
    X(1, 0x054000, RP1_INT_SPI1, RP1_SPI1_NUM_CS, RP1_DMA_SPI1_RX)           \
    X(2, 0x058000, RP1_INT_SPI2, RP1_SPI2_NUM_CS, RP1_DMA_SPI2_RX)           \
    X(3, 0x05c000, RP1_INT_SPI3, RP1_SPI3_NUM_CS, RP1_DMA_SPI3_RX)           \
    X(5, 0x064000, RP1_INT_SPI5, RP1_SPI5_NUM_CS, RP1_DMA_SPI5_RX)           \
    X(6, 0x068000, RP1_INT_SPI6, RP1_SPI6_NUM_CS, RP1_DMA_SPI6_RX)

/* The same by index; the slaves have no chip selects */
typedef struct RP1SPIInfo {
    uint32_t base;
    uint8_t irq;
    uint8_t num_cs;
    uint8_t dma_rx;
} RP1SPIInfo;

extern const RP1SPIInfo rp1_spi_info[RP1_NUM_SPI];

/* include/dt-bindings/clock/raspberrypi,rp1-clocks.h */
enum {
    RP1_PLL_SYS_CORE = 0,
    RP1_PLL_SYS = 3,
    RP1_PLL_SYS_SEC = 9,
    RP1_CLK_SYS = 12,
    RP1_CLK_UART = 15,
    RP1_CLK_ETH,
    RP1_CLK_PWM0,
    RP1_CLK_PWM1,
    RP1_CLK_ETH_TSU = 29,
};

#endif /* HW_MISC_RP1_MAP_H */
