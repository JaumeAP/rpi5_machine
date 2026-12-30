/*
 * Synopsys DesignWare AXI DMA Controller (DW_axi_dmac)
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DMA_DW_AXI_DMAC_H
#define HW_DMA_DW_AXI_DMAC_H

#include "hw/core/sysbus.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_DW_AXI_DMAC "dw-axi-dmac"
OBJECT_DECLARE_SIMPLE_TYPE(DWAXIDMACState, DW_AXI_DMAC)

#define DW_AXI_DMAC_MAX_CHANNELS    8
#define DW_AXI_DMAC_NUM_REQS        64

/*
 * The two request lines of a handshake interface: the peripheral is ready
 * for a burst, whose length it agrees on with the channel's software, or
 * for one item, which only the end of a block shorter than a burst uses.
 */
enum {
    DW_DMA_REQ_BURST,
    DW_DMA_REQ_SINGLE,
    DW_DMA_NUM_REQ_LINES,
};
#define DW_AXI_DMAC_BURST_REQ       "burst-req"
#define DW_AXI_DMAC_SINGLE_REQ      "single-req"

/* The widest item is of 64 bytes: room for one that waits and one more */
#define DW_AXI_DMAC_FIFO_SIZE       128

typedef struct DWAXIDMACChannel {
    uint64_t sar;
    uint64_t dar;
    uint64_t llp;
    uint64_t ctl;
    uint64_t cfg;
    uint32_t block_ts;
    uint32_t int_ena;
    uint32_t int_status;
    uint32_t int_signal;

    bool enabled;
    bool suspended;
    bool stalled;               /* its list item was not valid */
    bool in_block;
    uint64_t lli;               /* where the block's list item is */
    uint32_t items_left;        /* source items the block has yet to read */
    uint32_t src_credit;        /* items left of a transaction under way */
    uint32_t dst_credit;
    uint32_t fifo_used;
    uint8_t fifo[DW_AXI_DMAC_FIFO_SIZE];
} DWAXIDMACChannel;

/*
 * A DMA controller of up to 8 channels, configured with more than 16
 * handshake interfaces, which gives CHx_CFG its second layout.
 *
 * MMIO region 0: the registers.
 * Interrupt output: the combined one.
 * Named GPIO inputs "burst-req" and "single-req": the peripherals' requests,
 * by the number of their handshake interface.
 * Properties: "num-channels", "component-version" (COMPVER) and the link
 * "dma", the memory it reaches.
 */
struct DWAXIDMACState {
    /*< private >*/
    SysBusDevice parent_obj;

    /*< public >*/
    MemoryRegion mmio;
    MemoryRegion *dma_mr;
    AddressSpace dma_as;
    qemu_irq irq;
    /* Runs the channels, on the virtual clock: not while the VM is stopped */
    QEMUTimer timer;
    bool running;

    uint8_t num_channels;
    uint32_t component_version;

    uint32_t cfg;
    uint32_t common_int_ena;
    uint32_t common_int_signal;
    uint64_t burst_req;
    uint64_t single_req;
    DWAXIDMACChannel ch[DW_AXI_DMAC_MAX_CHANNELS];
};

#endif /* HW_DMA_DW_AXI_DMAC_H */
