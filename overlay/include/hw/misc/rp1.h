/*
 * Raspberry Pi RP1 peripheral controller
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_RP1_H
#define HW_MISC_RP1_H

#include "hw/audio/designware_i2s.h"
#include "hw/char/pl011.h"
#include "hw/core/sysbus.h"
#include "hw/dma/dw_axi_dmac.h"
#include "hw/gpio/rp1_gpio.h"
#include "hw/i2c/designware_i2c.h"
#include "hw/misc/rp1_adc.h"
#include "hw/misc/rp1_clocks.h"
#include "hw/misc/rp1_firmware.h"
#include "hw/misc/rp1_pio.h"
#include "hw/misc/rp1_pwm.h"
#include "hw/misc/rp1_regfile.h"
#include "hw/net/cadence_gem.h"
#include "hw/pci/pci_device.h"
#include "hw/sd/rp1_sdio.h"
#include "hw/ssi/dw_apb_ssi.h"
#include "hw/usb/hcd-dwc3.h"
#include "qom/object.h"
#include "qemu/units.h"

#define TYPE_RP1 "rp1"
OBJECT_DECLARE_SIMPLE_TYPE(RP1State, RP1)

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
#define RP1_INT_UART(n)         ((n) ? RP1_INT_UART1 + (n) - 1 : RP1_INT_UART0)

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

/* The SPI controllers; the slaves, without a model, have no chip selects */
typedef struct RP1SPIInfo {
    uint32_t base;
    uint8_t irq;
    uint8_t num_cs;
    uint8_t dma_rx;
} RP1SPIInfo;

extern const RP1SPIInfo rp1_spi_info[RP1_NUM_SPI];

/*
 * The PCI function of the RP1 and, behind its BARs, the chip's peripherals.
 *
 * GPIO inputs 0 to RP1_NUM_IRQS - 1 are the interrupt lines of the
 * peripherals, numbered as the device tree numbers them, which the
 * MSIX_CFG registers turn into MSI-X messages. The peripherals sit on
 * "bus", so what resets the function (PERST#, a bus or system reset)
 * resets them.
 */
struct RP1State {
    /*< private >*/
    PCIDevice parent_obj;

    /*< public >*/
    BusState bus;
    MemoryRegion msix_bar;
    MemoryRegion periph;            /* BAR1; offset 0 is RP1's 0x4000_0000 */
    MemoryRegion sram;              /* BAR2 */
    MemoryRegion sysinfo;
    MemoryRegion pcie_cfg;
    MemoryRegion ticks_mr;
    MemoryRegion dma_tick_mr;
    MemoryRegion eth_cfg_mr;
    MemoryRegion dma;               /* what the bus-mastering blocks see */
    MemoryRegion dma_pcie;
    MemoryRegion dma_sram;
    MemoryRegion dmac_bus;          /* the same, and the peripherals */
    MemoryRegion dmac_dma;
    MemoryRegion dmac_periph;

    RP1ClocksState clocks;
    RP1GpioState gpio;
    RP1PIOState pio;
    RP1FirmwareState firmware;
    PL011State uart[RP1_NUM_UARTS];
    DesignWareI2CState i2c[RP1_NUM_I2C];
    /* Of the masters: SPI4 and SPI7 are slaves, without a model */
    DWAPBSSIState spi[RP1_NUM_SPI];
    RP1ADCState adc;
    RP1PWMState pwm[RP1_NUM_PWM];
    RP1SDIOState sdio[RP1_NUM_SDIO];
    CadenceGEMState gem;
    USBDWC3 usb[RP1_NUM_USB];
    DWAXIDMACState dmac;
    DesignWareI2SState i2s[RP1_NUM_I2S];

    uint32_t control;               /* PCIE_CFG CONTROL */
    uint32_t msix_cfg[RP1_NUM_MSIX_CFG];
    uint64_t lines;                 /* the interrupt sources' levels */
    uint64_t masked;                /* waiting for IACK */
    uint64_t asserted;              /* what the MSI-X edge detector last saw */
    uint32_t ticks[RP1_NUM_TICKS_REGS];
    uint32_t dma_tick[RP1_NUM_DMA_TICK_REGS];
    uint32_t eth_cfg[RP1_NUM_ETH_CFG_REGS];
    uint32_t pcie_ext[RP1_NUM_PCIE_EXT_REGS];
};

#endif /* HW_MISC_RP1_H */
