/*
 * Synopsys DesignWare APB Synchronous Serial Interface (DW_apb_ssi)
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SSI_DW_APB_SSI_H
#define HW_SSI_DW_APB_SSI_H

#include "hw/core/sysbus.h"
#include "hw/dma/dw_dma_req.h"
#include "hw/ssi/ssi.h"
#include "qemu/fifo32.h"
#include "qom/object.h"

#define TYPE_DW_APB_SSI "dw-apb-ssi"
OBJECT_DECLARE_SIMPLE_TYPE(DWAPBSSIState, DW_APB_SSI)

#define DW_APB_SSI_MAX_CS       16

/*
 * A serial master.
 *
 * MMIO region 0: the registers.
 * Interrupt output: the combined one.
 * Named GPIO outputs "cs": the "num-cs" chip selects, active low. The board
 * connects them to the devices on the SSI bus.
 * Named GPIO outputs "dma-tx" and "dma-rx": the requests to a DMA controller,
 * for a burst and for a single item (DW_DMA_REQ_*).
 * Properties, which are the choices made where the IP is synthesized:
 * "fifo-depth" (of each FIFO, 2 to 256), "num-cs", "id" (IDR),
 * "component-version" (SSI_VERSION_ID), and "bus-name", the SSI bus's.
 */
struct DWAPBSSIState {
    /*< private >*/
    SysBusDevice parent_obj;

    /*< public >*/
    MemoryRegion mmio;
    SSIBus *bus;
    qemu_irq irq;
    qemu_irq cs[DW_APB_SSI_MAX_CS];
    qemu_irq dma_tx[DW_DMA_NUM_REQ_LINES];
    qemu_irq dma_rx[DW_DMA_NUM_REQ_LINES];

    char *bus_name;
    uint16_t fifo_depth;
    uint8_t num_cs;
    uint32_t id;
    uint32_t component_version;

    Fifo32 tx_fifo;
    Fifo32 rx_fifo;
    uint32_t ctrlr0;
    uint32_t ctrlr1;
    uint32_t mwcr;
    uint32_t ser;
    uint32_t baudr;
    uint32_t txftlr;
    uint32_t rxftlr;
    uint32_t imr;
    uint32_t latched;           /* RISR's bits that a read clears */
    uint32_t dmacr;
    uint32_t dmatdlr;
    uint32_t dmardlr;
    uint32_t rx_sample_dly;
    uint32_t spi_ctrlr0;
    uint32_t txd_drive_edge;
    bool enabled;

    bool transferring;          /* the selected chip selects are asserted */
    bool control_sent;          /* EEPROM read: data follows */
    uint32_t rx_left;           /* frames still to receive, without sending */
    uint32_t polls;             /* reads of SR since the last of or to DR */
};

#endif /* HW_SSI_DW_APB_SSI_H */
