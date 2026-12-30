/*
 * Raspberry Pi RP1 GPIO
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_GPIO_RP1_GPIO_H
#define HW_GPIO_RP1_GPIO_H

#include "hw/core/sysbus.h"
#include "hw/core/timed_irq.h"
#include "qom/object.h"
#include "qemu/notify.h"
#include "qemu/units.h"

#define TYPE_RP1_GPIO "rp1-gpio"
OBJECT_DECLARE_SIMPLE_TYPE(RP1GpioState, RP1_GPIO)

#define RP1_GPIO_NUM_PINS       54
#define RP1_GPIO_NUM_BANKS      3
/* A pin's functions for peripherals, a0 to a8 but for a5, SYS_RIO */
#define RP1_GPIO_NUM_FUNCS      9
/* Interrupt destinations: RP1's two processors and the host */
#define RP1_GPIO_NUM_DESTS      3
/* IO_BANK, SYS_RIO and PADS, each three banks of 16 KiB */
#define RP1_GPIO_REGION_SIZE    (RP1_GPIO_NUM_BANKS * 16 * KiB)

#define RP1_GPIO_FUNC_OUT(pin, func)    ((func) * RP1_GPIO_NUM_PINS + (pin))

/*
 * MMIO regions: 0 IO_BANK, 1 SYS_RIO, 2 PADS.
 * Interrupt outputs: one for each bank.
 * GPIO inputs: what a device outside drives a pin to: 0 low, positive
 * high, negative nothing. A pin starts with nothing driving it.
 * GPIO outputs: the level of each pin.
 * Named GPIO inputs "func-out": the output of the peripheral that function
 * f of a pin selects, number RP1_GPIO_FUNC_OUT(pin, f). A peripheral that
 * has never set its input, or that has set it to a negative level, does not
 * drive the pin.
 * Properties "gpio0" to "gpio53": a pin's level when read; "low", "high"
 * or "open" set what drives it, as the inputs do.
 */
struct RP1GpioState {
    /*< private >*/
    SysBusDevice parent_obj;

    /*< public >*/
    MemoryRegion io_bank;
    MemoryRegion rio;
    MemoryRegion pads;
    qemu_irq irq[RP1_GPIO_NUM_BANKS];
    qemu_irq pin[RP1_GPIO_NUM_PINS];
    /* Of every pin, a TimedEdge: its level, and what the peripherals see */
    NotifierList watchers;
    NotifierList input_watchers;

    uint32_t ctrl[RP1_GPIO_NUM_PINS];
    uint32_t edges[RP1_GPIO_NUM_PINS];      /* STATUS's latched events */
    uint32_t pad[RP1_GPIO_NUM_PINS];
    uint32_t rio_out[RP1_GPIO_NUM_BANKS];
    uint32_t rio_oe[RP1_GPIO_NUM_BANKS];
    uint32_t inte[RP1_GPIO_NUM_DESTS * RP1_GPIO_NUM_BANKS];
    uint32_t intf[RP1_GPIO_NUM_DESTS * RP1_GPIO_NUM_BANKS];
    uint32_t voltage[RP1_GPIO_NUM_BANKS];

    /* One bit for each pin */
    uint64_t ext_driven;
    uint64_t ext_level;
    uint64_t func_driven[RP1_GPIO_NUM_FUNCS];
    uint64_t func_level[RP1_GPIO_NUM_FUNCS];
    uint64_t level;                         /* of the pin */
    uint64_t input;                         /* past its input buffer */
    uint64_t to_peri;                       /* and past INOVER */
};

TimedPin rp1_gpio_get_pin(RP1GpioState *s, unsigned pin);

#endif /* HW_GPIO_RP1_GPIO_H */
