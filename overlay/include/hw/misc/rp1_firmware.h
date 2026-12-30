/*
 * Raspberry Pi RP1 firmware, as the host sees it
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_RP1_FIRMWARE_H
#define HW_MISC_RP1_FIRMWARE_H

#include "hw/core/sysbus.h"
#include "hw/misc/rp1_pio.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_RP1_FIRMWARE "rp1-firmware"
OBJECT_DECLARE_SIMPLE_TYPE(RP1FirmwareState, RP1_FIRMWARE)

/* The memory for messages: the last 256 bytes of the SRAM */
#define RP1_FIRMWARE_SHMEM_SIZE     0x100

/*
 * MMIO region 0: SYSCFG, with the doorbells between RP1's processors and
 * the host.
 * Interrupt output 0: the host's doorbells.
 * Properties:
 *  "pio": the block most requests are for, an rp1-pio.
 *  "periph": the peripherals, from the RP1's 0x4000_0000 on.
 *  "sram": the shared SRAM.
 *  "latency": from the doorbell to the answer, in nanoseconds.
 */
struct RP1FirmwareState {
    /*< private >*/
    SysBusDevice parent_obj;

    /*< public >*/
    MemoryRegion iomem;
    qemu_irq irq;

    RP1PIOState *pio;
    MemoryRegion *periph;
    MemoryRegion *sram;
    uint32_t latency;

    AddressSpace periph_as;
    QEMUTimer *timer;

    uint32_t proc_events;
    uint32_t host_events;
    uint32_t host_event_irq_en;

    uint32_t used_instrs;       /* of the PIO's memory, one bit for each */
    uint32_t claimed_sms;
    int64_t flags_until;        /* the end of a wait for FIFO flags, or 0 */
};

#endif /* HW_MISC_RP1_FIRMWARE_H */
