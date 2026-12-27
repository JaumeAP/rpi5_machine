/*
 * Raspberry Pi RP1 SD/eMMC host controller
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SD_RP1_SDIO_H
#define HW_SD_RP1_SDIO_H

#include "hw/core/sysbus.h"
#include "hw/sd/sdhci.h"
#include "qom/object.h"

#define TYPE_RP1_SDIO "rp1-sdio"
OBJECT_DECLARE_SIMPLE_TYPE(RP1SDIOState, RP1_SDIO)

#define RP1_SDIO_CFG_SIZE       0x4000      /* with its atomic aliases */
#define RP1_SDIO_CFG_NUM_REGS   (0x24 / 4)

/*
 * Properties: "bus-name", the slot's SD bus; "dma" is that of the "sdhci"
 * child.
 *
 * MMIO region 0: the host's registers; region 1: its configuration block,
 * "sdioN_cfg" in the RP1's map; IRQ 0: the host's interrupt
 */
struct RP1SDIOState {
    /*< private >*/
    SysBusDevice parent_obj;

    /*< public >*/
    SDHCIState sdhci;
    MemoryRegion cfg_iomem;
    char *bus_name;

    uint32_t cfg[RP1_SDIO_CFG_NUM_REGS];
};

#endif /* HW_SD_RP1_SDIO_H */
