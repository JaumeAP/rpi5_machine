/*
 * Building blocks for models of IEEE 1588 clocks and time stampers
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qemu/bitops.h"
#include "qemu/host-utils.h"
#include "qemu/timer.h"
#include "hw/net/ptp_model.h"

#define PPT_ONE                 1000000000000ULL

/*
 * A clock is set to seconds of this many bits, as IEEE 1588 has them. From
 * there it counts on, so that later is always more: whoever reads it takes
 * the bits there are.
 */
#define PTP_SEC_BITS            48

/* @a * @b / @c, which must fit in 64 bits */
static uint64_t ptp_muldiv(uint64_t a, uint64_t b, uint64_t c)
{
    uint64_t lo, hi;

    mulu64(&lo, &hi, a, b);
    divu128(&lo, &hi, c);
    return lo;
}

/* The ticks between the start of @span and @when, and the part of one left */
static uint64_t ptp_span_ticks(const PTPClockSpan *span, int64_t when,
                               uint64_t *phase)
{
    uint64_t lo, hi;

    if (when <= span->start) {
        *phase = span->phase;
        return 0;
    }
    mulu64(&lo, &hi, when - span->start, span->rate);
    *phase = lo + span->phase;
    return hi + (*phase < lo);
}

/* What the clock shows @ticks after the start of @span */
static PTPTime ptp_span_time(const PTPClockSpan *span, uint64_t ticks)
{
    PTPTime t = span->time;
    uint64_t lo, hi;

    /* 2^-32 ns; the nanoseconds of centuries fit in the 96 bits above it */
    mulu64(&lo, &hi, ticks, span->inc);
    lo += t.frac;
    hi += lo < t.frac;
    t.frac = lo;
    lo = lo >> 32 | hi << 32;
    hi >>= 32;
    lo += t.ns;
    hi += lo < t.ns;
    t.ns = divu128(&lo, &hi, NANOSECONDS_PER_SECOND);
    t.sec += lo;
    return t;
}

/* Start a span at @now that goes on as the last one did */
static PTPClockSpan *ptp_clock_next(PTPClock *c, int64_t now)
{
    const PTPClockSpan *old = &c->span[c->cur];
    PTPClockSpan next = *old;
    uint64_t ticks = ptp_span_ticks(old, now, &next.phase);

    next.start = MAX(old->start, now);
    next.time = ptp_span_time(old, ticks);
    if (next.start != old->start) {
        c->cur = (c->cur + 1) % PTP_CLOCK_SPANS;
    }
    c->span[c->cur] = next;
    return &c->span[c->cur];
}

void ptp_clock_reset(PTPClock *c, int64_t now)
{
    memset(c, 0, sizeof(*c));
    for (int i = 0; i < PTP_CLOCK_SPANS; i++) {
        c->span[i].start = now;
    }
}

void ptp_clock_set_oscillator(PTPClock *c, int64_t now, uint32_t hz,
                              int64_t ppt)
{
    PTPClockSpan *span = ptp_clock_next(c, now);
    uint64_t lo = 0, hi = hz;

    assert(hz < NANOSECONDS_PER_SECOND);
    assert(ppt >= -PTP_CLOCK_MAX_ERROR_PPT && ppt <= PTP_CLOCK_MAX_ERROR_PPT);
    /* Rounded up, so that a whole number of ticks is over when it should be */
    if (divu128(&lo, &hi, NANOSECONDS_PER_SECOND)) {
        lo++;
    }
    if (ppt < 0) {
        lo -= ptp_muldiv(lo, -ppt, PPT_ONE);
    } else if (ppt > 0) {
        lo += ptp_muldiv(lo, ppt, PPT_ONE) + 1;
    }
    span->rate = lo;
}

void ptp_clock_set_increment(PTPClock *c, int64_t now, uint64_t inc)
{
    ptp_clock_next(c, now)->inc = inc;
}

void ptp_clock_set_time(PTPClock *c, int64_t now, PTPTime time)
{
    time.sec = extract64(time.sec, 0, PTP_SEC_BITS);
    ptp_clock_next(c, now)->time = time;
}

void ptp_clock_step(PTPClock *c, int64_t now, int64_t ns)
{
    PTPTime *t = &ptp_clock_next(c, now)->time;
    int64_t sec = ns / NANOSECONDS_PER_SECOND;
    int64_t left = (int64_t)t->ns + ns % NANOSECONDS_PER_SECOND;

    if (left < 0) {
        left += NANOSECONDS_PER_SECOND;
        sec--;
    } else if (left >= NANOSECONDS_PER_SECOND) {
        left -= NANOSECONDS_PER_SECOND;
        sec++;
    }
    t->sec = extract64(t->sec + sec, 0, PTP_SEC_BITS);
    t->ns = left;
}

PTPTime ptp_clock_get(const PTPClock *c, int64_t when)
{
    uint32_t i = c->cur;
    uint64_t phase;

    while (when < c->span[i].start) {
        uint32_t older = (i + PTP_CLOCK_SPANS - 1) % PTP_CLOCK_SPANS;

        if (older == c->cur) {
            break;
        }
        i = older;
    }
    return ptp_span_time(&c->span[i],
                         ptp_span_ticks(&c->span[i], when, &phase));
}

int64_t ptp_clock_when(const PTPClock *c, PTPTime time)
{
    const PTPClockSpan *span = &c->span[c->cur];
    uint64_t sec = time.sec - span->time.sec;
    int64_t ns = (int64_t)time.ns - span->time.ns;
    uint64_t lo, hi, ticks;
    bool more;

    if (ptp_time_cmp(time, span->time) <= 0) {
        return span->start;
    }
    if (!span->inc || !span->rate) {
        return INT64_MAX;
    }
    if (ns < 0) {
        ns += NANOSECONDS_PER_SECOND;
        sec--;
    }
    if (sec > INT64_MAX / NANOSECONDS_PER_SECOND - 1) {
        return INT64_MAX;
    }

    /* The ticks it takes to go that far, rounded up */
    lo = sec * NANOSECONDS_PER_SECOND + ns;
    hi = lo >> 32;
    lo = lo << 32 | time.frac;
    hi -= lo < span->time.frac;
    lo -= span->time.frac;
    more = divu128(&lo, &hi, span->inc);
    if (hi || lo == UINT64_MAX) {
        return INT64_MAX;
    }
    ticks = lo + more;

    /* And the nanoseconds these take, (ticks * 2^64 - phase) / rate */
    lo = -span->phase;
    hi = ticks - !!span->phase;
    more = divu128(&lo, &hi, span->rate);
    if (hi || lo >= (uint64_t)INT64_MAX - span->start) {
        return INT64_MAX;
    }
    return span->start + lo + more;
}

char *ptp_clock_describe(const PTPClock *c, int64_t when)
{
    PTPTime time = ptp_clock_get(c, when);

    return g_strdup_printf("%" PRId64 " %" PRIu64 ".%09" PRIu32, when, time.sec,
                           time.ns);
}

bool ptp_visit_error_ppt(Visitor *v, const char *name, int64_t *ppt,
                         Error **errp)
{
    int64_t value;

    if (!visit_type_int64(v, name, &value, errp)) {
        return false;
    }
    if (value < -PTP_CLOCK_MAX_ERROR_PPT || value > PTP_CLOCK_MAX_ERROR_PPT) {
        error_setg(errp, "%s is up to 10^9, a part in a thousand", name);
        return false;
    }
    *ppt = value;
    return true;
}

const VMStateDescription vmstate_ptp_time = {
    .name = "ptp-time",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(sec, PTPTime),
        VMSTATE_UINT32(ns, PTPTime),
        VMSTATE_UINT32(frac, PTPTime),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_ptp_clock_span = {
    .name = "ptp-clock-span",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_INT64(start, PTPClockSpan),
        VMSTATE_UINT64(rate, PTPClockSpan),
        VMSTATE_UINT64(phase, PTPClockSpan),
        VMSTATE_UINT64(inc, PTPClockSpan),
        VMSTATE_STRUCT(time, PTPClockSpan, 1, vmstate_ptp_time, PTPTime),
        VMSTATE_END_OF_LIST()
    }
};

static bool ptp_clock_post_load(void *opaque, int version_id, Error **errp)
{
    PTPClock *c = opaque;

    if (c->cur >= PTP_CLOCK_SPANS) {
        error_setg(errp, "ptp-clock: span %" PRIu32 " of %d", c->cur,
                   PTP_CLOCK_SPANS);
        return false;
    }
    return true;
}

const VMStateDescription vmstate_ptp_clock = {
    .name = "ptp-clock",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load_errp = ptp_clock_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(span, PTPClock, PTP_CLOCK_SPANS, 1,
                             vmstate_ptp_clock_span, PTPClockSpan),
        VMSTATE_UINT32(cur, PTPClock),
        VMSTATE_END_OF_LIST()
    }
};
