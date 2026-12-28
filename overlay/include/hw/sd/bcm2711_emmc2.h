/*
 * Broadcom BCM2711 EMMC2 SD host controller
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SD_BCM2711_EMMC2_H
#define HW_SD_BCM2711_EMMC2_H

#include "hw/core/sysbus.h"
#include "hw/sd/sdhci.h"
#include "qom/object.h"

#define TYPE_BCM2711_EMMC2 "bcm2711-emmc2"
OBJECT_DECLARE_SIMPLE_TYPE(BCM2711EMMC2State, BCM2711_EMMC2)

#define BCM2711_EMMC2_SIZE      0x100

/*
 * One MMIO region, BCM2711_EMMC2_SIZE bytes, that takes accesses of 32
 * bits only; one interrupt; and the slot, the SD bus "sd-bus" of @sdhci.
 */
struct BCM2711EMMC2State {
    /*< private >*/
    SysBusDevice parent_obj;

    /*< public >*/
    SDHCIState sdhci;
    MemoryRegion iomem;
    /* Until when the host loses another write to each word, in ns */
    int64_t busy_until[BCM2711_EMMC2_SIZE / 4];
};

#endif /* HW_SD_BCM2711_EMMC2_H */
