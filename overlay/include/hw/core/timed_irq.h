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
#include "qemu/notify.h"

/*
 * A device that drives a line from a timer runs some microseconds after the
 * time the line should have changed, more on a busy host. It says so with
 * timed_irq_set(), and what the line drives reads that time, of
 * QEMU_CLOCK_VIRTUAL, with timed_irq_when() while it handles the change; it
 * is the current one when nobody said. The caller holds the BQL.
 */
void timed_irq_set(qemu_irq irq, int level, int64_t when);
int64_t timed_irq_when(void);

/*
 * The same for what is not a line, such as a frame on a network: what is
 * called between these two reads @when. The second takes what the first gave.
 */
int64_t timed_enter(int64_t when);
void timed_leave(int64_t outer);

/*
 * What the devices with pins tell the Notifiers of each change of one: a
 * line has one receiver, and a pin may have several that look at it.
 */
typedef struct TimedEdge {
    unsigned pin;
    bool level;
    int64_t when;
} TimedEdge;

/* A pin as those devices give it to whoever is beside the board */
typedef struct TimedPin {
    NotifierList *watchers;     /* of its changes, and maybe of other pins' */
    unsigned number;            /* the one of its TimedEdges */
    qemu_irq drive;             /* from outside: 0, 1, or -1 for nothing */
    bool level;                 /* now */
} TimedPin;

#endif /* HW_CORE_TIMED_IRQ_H */
