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
#include "hw/misc/rp1_map.h"
#include "hw/misc/rp1_pio.h"
#include "hw/misc/rp1_pwm.h"
#include "hw/misc/rp1_regfile.h"
#include "hw/net/cadence_gem.h"
#include "hw/pci/pci_device.h"
#include "hw/sd/rp1_sdio.h"
#include "hw/ssi/dw_apb_ssi.h"
#include "hw/usb/hcd-dwc3.h"
#include "qom/object.h"

#define TYPE_RP1 "rp1"
OBJECT_DECLARE_SIMPLE_TYPE(RP1State, RP1)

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
