/*
 * Lines whose changes have a time of their own
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_CORE_TIMED_IRQ_H
#define HW_CORE_TIMED_IRQ_H

#include "hw/core/irq.h"

/*
 * A device that drives a line from a timer runs some microseconds after the
 * time the line should have changed, more on a busy host. It says so with
 * timed_irq_set(), and what the line drives reads that time, of
 * QEMU_CLOCK_VIRTUAL, with timed_irq_when() while it handles the change; it
 * is the current one when nobody said. The caller holds the BQL.
 */
void timed_irq_set(qemu_irq irq, int level, int64_t when);
int64_t timed_irq_when(void);

#endif /* HW_CORE_TIMED_IRQ_H */
