/*
 * The requests of a peripheral to a Synopsys DesignWare DMA controller
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DMA_DW_DMA_REQ_H
#define HW_DMA_DW_DMA_REQ_H

#include "hw/core/irq.h"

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

/* Drive the @lines of one interface */
static inline void dw_dma_set_req(qemu_irq *lines, bool burst, bool single)
{
    qemu_set_irq(lines[DW_DMA_REQ_BURST], burst);
    qemu_set_irq(lines[DW_DMA_REQ_SINGLE], single);
}

#endif /* HW_DMA_DW_DMA_REQ_H */
