/*
 * Raspberry Pi RP1 pulse-width modulator
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_RP1_PWM_H
#define HW_MISC_RP1_PWM_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_RP1_PWM "rp1-pwm"
OBJECT_DECLARE_SIMPLE_TYPE(RP1PWMState, RP1_PWM)

#define RP1_PWM_SIZE            0x4000      /* with its atomic aliases */
#define RP1_PWM_NUM_CHANNELS    4
#define RP1_PWM_NUM_REGS        (0x64 / 4)

/*
 * QOM properties:
 *  "duty0" to "duty3": the share of the time each output is high, in parts
 *  per million; read-only
 *
 * MMIO region 0: the registers; IRQ 0: the interrupt
 */
struct RP1PWMState {
    /*< private >*/
    SysBusDevice parent_obj;

    /*< public >*/
    MemoryRegion iomem;
    qemu_irq irq;

    uint32_t regs[RP1_PWM_NUM_REGS];
    /* What the outputs go by, from the last SET_UPDATE */
    uint32_t enabled;
    uint32_t ctrl[RP1_PWM_NUM_CHANNELS];
    uint32_t common_range;
};

#endif /* HW_MISC_RP1_PWM_H */
