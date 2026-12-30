/*
 * Raspberry Pi RP1 peripheral controller
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_RP1_H
#define HW_MISC_RP1_H

#include "hw/char/pl011.h"
#include "hw/core/sysbus.h"
#include "hw/gpio/rp1_gpio.h"
#include "hw/i2c/designware_i2c.h"
#include "hw/misc/rp1_adc.h"
#include "hw/misc/rp1_clocks.h"
#include "hw/misc/rp1_pwm.h"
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
#define RP1_CLOCKS_BASE         0x018000
#define RP1_UART_BASE(n)        (0x030000 + (n) * RP1_BLOCK_SIZE)
#define RP1_I2C_BASE(n)         (0x070000 + (n) * RP1_BLOCK_SIZE)
#define RP1_PWM_BASE(n)         (0x098000 + (n) * RP1_BLOCK_SIZE)
#define RP1_SDIO_CFG_BASE(n)    (0x0b0000 + (n) * RP1_BLOCK_SIZE)
#define RP1_ADC_BASE            0x0c8000
#define RP1_IO_BANK_BASE        0x0d0000
#define RP1_SYS_RIO_BASE        0x0e0000
#define RP1_PADS_BASE           0x0f0000
#define RP1_ETH_BASE            0x100000
#define RP1_PCIE_CFG_BASE       0x108000
#define RP1_SDIO_BASE(n)        (0x180000 + (n) * RP1_BLOCK_SIZE)
#define RP1_USB_BASE(n)         (0x200000 + (n) * MiB)
#define RP1_SPI0_BASE           0x050000
#define RP1_SPI0_NUM_CS         4
#define RP1_SPI1_BASE           0x054000
#define RP1_SPI1_NUM_CS         3
#define RP1_SPI2_BASE           0x058000
#define RP1_SPI2_NUM_CS         2
#define RP1_SPI3_BASE           0x05c000
#define RP1_SPI3_NUM_CS         2
#define RP1_SPI5_BASE           0x064000
#define RP1_SPI5_NUM_CS         2
#define RP1_SPI6_BASE           0x068000
#define RP1_SPI6_NUM_CS         3
#define RP1_SPI8_BASE           0x04c000
#define RP1_SPI8_NUM_CS         2

/* include/dt-bindings/mfd/rp1.h */
enum {
    RP1_INT_IO_BANK0 = 0,
    RP1_INT_PWM0 = 5,
    RP1_INT_ETH,
    RP1_INT_I2C0,
    RP1_INT_SDIO0 = 17,
    RP1_INT_SPI0 = 19,
    RP1_INT_SPI1,
    RP1_INT_SPI2,
    RP1_INT_SPI3,
    RP1_INT_SPI5 = 24,
    RP1_INT_UART0 = 25,
    RP1_INT_USBHOST0_0 = 31,
    RP1_INT_USBHOST1_0 = 36,
    RP1_INT_PWM1 = 41,
    RP1_INT_UART1,
    RP1_INT_ADC_FIFO = 52,
    RP1_INT_SPI6 = 54,
    RP1_INT_SPI8 = 56,
};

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
    MemoryRegion dma;               /* what the bus-mastering blocks see */
    MemoryRegion dma_pcie;
    MemoryRegion dma_sram;

    RP1ClocksState clocks;
    RP1GpioState gpio;
    PL011State uart[RP1_NUM_UARTS];
    DesignWareI2CState i2c[RP1_NUM_I2C];
    /* Of the masters: SPI4 and SPI7 are slaves, without a model */
    DWAPBSSIState spi[RP1_NUM_SPI];
    RP1ADCState adc;
    RP1PWMState pwm[RP1_NUM_PWM];
    RP1SDIOState sdio[RP1_NUM_SDIO];
    CadenceGEMState gem;
    USBDWC3 usb[RP1_NUM_USB];

    uint32_t control;               /* PCIE_CFG CONTROL */
    uint32_t msix_cfg[RP1_NUM_MSIX_CFG];
    uint64_t lines;                 /* the interrupt sources' levels */
    uint64_t masked;                /* waiting for IACK */
    uint64_t asserted;              /* what the MSI-X edge detector last saw */
};

#endif /* HW_MISC_RP1_H */
