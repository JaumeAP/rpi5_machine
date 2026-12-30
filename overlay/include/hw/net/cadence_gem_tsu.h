/*
 * Time stamp unit of the Cadence GEM
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_NET_CADENCE_GEM_TSU_H
#define HW_NET_CADENCE_GEM_TSU_H

#include "hw/net/ptp_message.h"
#include "qemu/timer.h"

/* Which frames have their time stored in their descriptors */
enum {
    GEM_BD_TS_NONE,
    GEM_BD_TS_PTP_EVENT,
    GEM_BD_TS_PTP,
    GEM_BD_TS_ALL,
};

/*
 * The first of these modes that takes a multicast frame, by its EtherType or
 * its UDP port alone: also in a VLAN, after IPv4 options, and whatever the
 * version of the message
 */
unsigned gem_ts_class(const uint8_t *buf, size_t len);

/* The event registers: event and peer event messages, each way */
#define GEM_TSU_NUM_EVENTS      4

/*
 * The part of a GEM that keeps the time: its timer registers, the ones that
 * hold when the last PTP event messages passed, and the comparison. The GEM
 * embeds it, gives it the accesses to its registers and the frames, and
 * passes on the interrupts it asks for.
 */
typedef struct CadenceGEMTSU {
    PTPClock clock;
    PTPTime event[GEM_TSU_NUM_EVENTS];
    uint32_t hz;                /* of the clock that drives the timer */
    int64_t error_ppt;          /* what it is off, in parts in 10^12 */
    uint32_t incr;
    uint32_t incr_sub_ns;       /* as last written */
    uint32_t cmp[3];            /* nanoseconds, seconds low and high */
    uint32_t enabled;           /* of the timer's interrupts, in ISR's bits */
    QEMUTimer *timer;           /* for the first of these two */
    int64_t compare_due;
    int64_t second_due;
    void (*interrupt)(void *opaque, uint32_t isr);
    void *opaque;
} CadenceGEMTSU;

/* @interrupt gets the bits of ISR that rise */
void gem_tsu_init(CadenceGEMTSU *tsu, uint32_t hz,
                  void (*interrupt)(void *opaque, uint32_t isr),
                  void *opaque);
void gem_tsu_finalize(CadenceGEMTSU *tsu);
void gem_tsu_reset(CadenceGEMTSU *tsu);

/* Whether the register at byte @offset is one of the unit's */
bool gem_tsu_has_reg(uint32_t offset);
uint32_t gem_tsu_read(CadenceGEMTSU *tsu, uint32_t offset);
void gem_tsu_write(CadenceGEMTSU *tsu, uint32_t offset, uint32_t value);

/* The interrupts not masked, in the bits of ISR */
void gem_tsu_enable(CadenceGEMTSU *tsu, uint32_t isr);
/* The error of the clock that drives the timer changes */
void gem_tsu_set_error(CadenceGEMTSU *tsu, int64_t ppt);

/* An event message passed at @when: note it, and ask for its interrupt */
void gem_tsu_event(CadenceGEMTSU *tsu, const PTPFrame *ptp, int64_t when,
                   bool transmitted);

extern const VMStateDescription vmstate_gem_tsu;

#endif /* HW_NET_CADENCE_GEM_TSU_H */
