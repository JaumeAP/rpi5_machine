/*
 * Broadcom BCM54210PE Ethernet PHY
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_NET_BCM54210PE_H
#define HW_NET_BCM54210PE_H

#include "hw/core/timed_irq.h"
#include "hw/net/gem_phy.h"
#include "hw/net/ptp_model.h"
#include "qemu/notify.h"
#include "qemu/timer.h"

#define TYPE_BCM54210PE "bcm54210pe"
OBJECT_DECLARE_SIMPLE_TYPE(BCM54210PEState, BCM54210PE)

#define BCM54210PE_NUM_EXP_REGS     0x1000
#define BCM54210PE_MAX_TX_STORE     64

typedef struct BCM54210PETimestamp {
    PTPTime time;
    uint16_t sequence_id;
    uint8_t type;               /* messageType */
} BCM54210PETimestamp;

/*
 * Named GPIO input "sync": what a device outside drives the SYNC_OUT pin to.
 * Named GPIO input "reset": the reset pin, active low. It resets what this
 * device has; the registers below 16 are the MAC model's.
 * Named GPIO output "sync-out": the level of that pin, whoever drives it.
 * Named GPIO output "int": the interrupt pin, low while there is one.
 *
 * Properties, all times in nanoseconds; the ones without a source for their
 * value are listed in docs/CM5.md:
 *  "clock-error-ppt": how far off the 125 MHz of the clock are, in parts in
 *      10^12; it can be set while the machine runs.
 *  "ingress-latency", "egress-latency": added to the time a frame is on the
 *      wire, for its time stamp.
 *  "sync-in-latency", "sync-out-latency": from an edge on the pin to its
 *      capture, and from the target time of a pulse to its edge.
 *  "tx-timestamps": how many transmit time stamps wait to be read.
 *  "clock-needs-link": the clock stands still without a carrier.
 *  "clock-time": read only, QEMU's virtual clock and what this one shows.
 */
struct BCM54210PEState {
    /*< private >*/
    GemPhyState parent_obj;

    /*< public >*/
    qemu_irq interrupt;
    qemu_irq sync_out;
    NotifierList watchers;                  /* of SYNC_OUT: a TimedEdge */

    /* Properties */
    int64_t clock_error_ppt;
    uint32_t ingress_latency;
    uint32_t egress_latency;
    uint32_t sync_in_latency;
    uint32_t sync_out_latency;
    uint32_t tx_depth;
    bool clock_needs_link;

    bool link;

    /* Registers */
    uint16_t regs[32];
    uint16_t shadow[32];                    /* behind register 0x1c */
    uint16_t aux[8];                        /* behind register 0x18 */
    uint16_t exp[BCM54210PE_NUM_EXP_REGS];  /* behind registers 0x17, 0x15 */

    /* The time code, and the 48-bit local time that pulses go by */
    PTPClock clock;
    PTPClock local;
    uint32_t nco_freq;                      /* as last loaded */

    /* The one heartbeat time stamp */
    bool heartbeat;                         /* waiting to be read */
    int64_t heartbeat_when;
    PTPTime heartbeat_time;
    uint32_t sync_in_edges;                 /* since the divider's last */

    /* Transmit time stamps, a ring */
    BCM54210PETimestamp tx[BCM54210PE_MAX_TX_STORE];
    uint32_t tx_first;
    uint32_t tx_count;

    /* The SYNC_OUT pin */
    bool ext_level;
    bool out_level;
    bool pin_level;
    /* The pulse to come, by its target in local time, as last loaded */
    uint64_t target;
    uint32_t interval;
    uint32_t width;
    bool armed;
    bool matched;               /* the target of the pulse to come is past */
    int64_t edge;                           /* when the output changes */
    QEMUTimer *timer;
};

/* SYNC_OUT */
TimedPin bcm54210pe_get_sync_pin(BCM54210PEState *s);

#endif /* HW_NET_BCM54210PE_H */
