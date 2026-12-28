/*
 * Building blocks for models of IEEE 1588 clocks and time stampers
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_NET_PTP_MODEL_H
#define HW_NET_PTP_MODEL_H

#include "migration/vmstate.h"

typedef struct PTPTime {
    uint64_t sec;
    uint32_t ns;
    uint32_t frac;      /* of a nanosecond, times 2^32 */
} PTPTime;

/*
 * A hardware clock counts the ticks of an oscillator and adds an increment,
 * with a fraction of a nanosecond, for each. QEMU_CLOCK_VIRTUAL stands for
 * true time, from which the oscillator may be off.
 *
 * The time shown is a pure function of the moment and of the settings, which
 * hold from one change to the next. The latest of these spans are kept, so
 * that a model can ask what the clock showed when an event really happened,
 * although the main loop got to it later and the guest may have adjusted the
 * clock in between. Nothing accumulates: the phase of the oscillator is
 * exact to 2^-64 of a tick.
 */
typedef struct PTPClockSpan {
    int64_t start;      /* QEMU_CLOCK_VIRTUAL, in nanoseconds */
    uint64_t rate;      /* ticks for each nanosecond, times 2^64 */
    uint64_t phase;     /* the part of a tick gone at @start, times 2^64 */
    uint64_t inc;       /* nanoseconds for each tick, times 2^32 */
    PTPTime time;       /* what the clock shows at @start */
} PTPClockSpan;

#define PTP_CLOCK_SPANS         16

typedef struct PTPClock {
    PTPClockSpan span[PTP_CLOCK_SPANS];
    uint32_t cur;       /* the span that goes on; before it, older ones */
} PTPClock;

/* The largest frequency error accepted, in parts in 10^12: 1000 ppm */
#define PTP_CLOCK_MAX_ERROR_PPT 1000000000LL

/* A stopped clock at 0, with its oscillator at rest */
void ptp_clock_reset(PTPClock *c, int64_t now);

/*
 * Settings that hold from @now on. An oscillator of 0 Hz stands still; the
 * others are below 1 GHz, and @ppt parts in 10^12 too fast, or slow.
 */
void ptp_clock_set_oscillator(PTPClock *c, int64_t now, uint32_t hz,
                              int64_t ppt);
void ptp_clock_set_increment(PTPClock *c, int64_t now, uint64_t inc);
void ptp_clock_set_time(PTPClock *c, int64_t now, PTPTime time);
void ptp_clock_step(PTPClock *c, int64_t now, int64_t ns);

/* What the clock shows, or did, at @when */
PTPTime ptp_clock_get(const PTPClock *c, int64_t when);

/* That, for a person or a script: @when, and seconds with nanoseconds */
char *ptp_clock_describe(const PTPClock *c, int64_t when);

/* Read a property for @ppt, which it leaves alone if the value is too large */
bool ptp_visit_error_ppt(Visitor *v, const char *name, int64_t *ppt,
                         Error **errp);

/*
 * The first nanosecond of QEMU_CLOCK_VIRTUAL at which the clock shows @time
 * or more if nothing else is set, INT64_MAX if it never does. That may be in
 * the past, but not before the last change of settings.
 */
int64_t ptp_clock_when(const PTPClock *c, PTPTime time);

static inline int ptp_time_cmp(PTPTime a, PTPTime b)
{
    if (a.sec != b.sec) {
        return a.sec < b.sec ? -1 : 1;
    }
    if (a.ns != b.ns) {
        return a.ns < b.ns ? -1 : 1;
    }
    return a.frac < b.frac ? -1 : a.frac > b.frac;
}

extern const VMStateDescription vmstate_ptp_clock;
extern const VMStateDescription vmstate_ptp_time;

#endif /* HW_NET_PTP_MODEL_H */
