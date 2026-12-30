/*
 * Raspberry Pi RP1 clocks
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_RP1_CLOCKS_H
#define HW_MISC_RP1_CLOCKS_H

#include "hw/core/clock.h"
#include "hw/core/sysbus.h"
#include "qom/object.h"
#include "qemu/units.h"

#define TYPE_RP1_CLOCKS "rp1-clocks"
OBJECT_DECLARE_SIMPLE_TYPE(RP1ClocksState, RP1_CLOCKS)

/* clocks_main, clocks_video, pll_sys, pll_audio and pll_video, 16 KiB each */
#define RP1_CLOCKS_SIZE         (5 * 16 * KiB)

#define RP1_CLOCKS_MAIN_REGS    0x240
#define RP1_CLOCKS_VIDEO_REGS   0x40
#define RP1_CLOCKS_PLL_REGS     0x1c
#define RP1_CLOCKS_NUM_PLLS     3

/*
 * MMIO region 0: the five blocks, one after the other as in RP1's map.
 * Clock output "i2s": clk_i2s, the I2S producer's bit clock.
 */
struct RP1ClocksState {
    /*< private >*/
    SysBusDevice parent_obj;

    /*< public >*/
    MemoryRegion iomem;
    Clock *clk_i2s;

    uint32_t main[RP1_CLOCKS_MAIN_REGS / 4];
    uint32_t video[RP1_CLOCKS_VIDEO_REGS / 4];
    uint32_t pll[RP1_CLOCKS_NUM_PLLS][RP1_CLOCKS_PLL_REGS / 4];
};

#endif /* HW_MISC_RP1_CLOCKS_H */
