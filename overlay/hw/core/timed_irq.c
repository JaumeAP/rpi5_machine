/*
 * Lines whose changes have a time of their own
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "hw/core/timed_irq.h"

/* The time of the change being handled, or -1; protected by the BQL */
static int64_t timed_irq_time = -1;

void timed_irq_set(qemu_irq irq, int level, int64_t when)
{
    int64_t outer = timed_irq_time;

    assert(bql_locked());
    timed_irq_time = when;
    qemu_set_irq(irq, level);
    timed_irq_time = outer;
}

int64_t timed_irq_when(void)
{
    return timed_irq_time >= 0 ? timed_irq_time
                               : qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}
