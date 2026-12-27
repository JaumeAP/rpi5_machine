/*
 * Raspberry Pi RP1 analogue-to-digital converter
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_RP1_ADC_H
#define HW_MISC_RP1_ADC_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_RP1_ADC "rp1-adc"
OBJECT_DECLARE_SIMPLE_TYPE(RP1ADCState, RP1_ADC)

#define RP1_ADC_SIZE            0x4000      /* with its atomic aliases */
#define RP1_ADC_NUM_INPUTS      4
#define RP1_ADC_FIFO_DEPTH      8

/*
 * QOM properties:
 *  "temperature": of the chip, in millidegrees Celsius
 *  "input0" to "input3": the external inputs' voltages, in millivolts
 *
 * MMIO region 0: the registers; IRQ 0: the FIFO's interrupt
 */
struct RP1ADCState {
    /*< private >*/
    SysBusDevice parent_obj;

    /*< public >*/
    MemoryRegion iomem;
    qemu_irq irq;
    QEMUTimer *timer;               /* the FIFO reaches its threshold */

    int32_t temperature;
    uint32_t input[RP1_ADC_NUM_INPUTS];

    uint32_t cs;
    uint32_t result;
    uint32_t fcs;
    uint32_t div;
    uint32_t inte;
    uint32_t intf;
    uint16_t fifo[RP1_ADC_FIFO_DEPTH];  /* the oldest sample first */
    uint32_t level;

    /* While it runs freely: when that began, and the conversions since */
    int64_t start_ns;
    uint64_t done;
};

#endif /* HW_MISC_RP1_ADC_H */
