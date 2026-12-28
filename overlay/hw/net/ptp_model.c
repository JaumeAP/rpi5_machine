/*
 * Building blocks for models of IEEE 1588 clocks and time stampers
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "qemu/timer.h"
#include "exec/icount.h"
#include "net/net.h"
#include "system/cpu-timers.h"
#include "hw/net/ptp_model.h"
#include "net/eth.h"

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
    ppt = MAX(MIN(ppt, PTP_CLOCK_MAX_ERROR_PPT), -PTP_CLOCK_MAX_ERROR_PPT);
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

bool ptp_frame_parse(const uint8_t *buf, size_t len, PTPFrame *ptp)
{
    const size_t l3 = sizeof(struct eth_header);
    uint16_t port = PTP_EVENT_PORT;

    ptp->udp = 0;
    if (len < l3) {
        return false;
    }

    switch (lduw_be_p(buf + 12)) {
    case ETH_P_PTP:
        ptp->transport = PTP_OVER_ETHERNET;
        ptp->header = l3;
        break;
    case ETH_P_IP:
        /* Version 4 and a header of 20 bytes, UDP, not a later fragment */
        if (len < l3 + 28 || buf[l3] != 0x45 || buf[l3 + 9] != IP_PROTO_UDP ||
            (lduw_be_p(buf + l3 + 6) & 0x1fff)) {
            return false;
        }
        ptp->transport = PTP_OVER_UDP4;
        ptp->udp = l3 + 20;
        ptp->header = ptp->udp + 8;
        break;
    case ETH_P_IPV6:
        if (len < l3 + 48 || buf[l3] >> 4 != 6 || buf[l3 + 6] != IP_PROTO_UDP) {
            return false;
        }
        ptp->transport = PTP_OVER_UDP6;
        ptp->udp = l3 + 40;
        ptp->header = ptp->udp + 8;
        break;
    default:
        return false;
    }

    if (ptp->udp) {
        port = lduw_be_p(buf + ptp->udp + 2);
        if (port != PTP_EVENT_PORT && port != PTP_GENERAL_PORT) {
            return false;
        }
    }
    if (len < ptp->header + PTP_HDR_LEN ||
        (buf[ptp->header + 1] & 0xf) != 2) {
        return false;
    }

    ptp->multicast = buf[0] & 1;
    ptp->type = buf[ptp->header] & 0xf;
    ptp->minor = buf[ptp->header + 1] >> 4;
    ptp->sequence_id = lduw_be_p(buf + ptp->header + PTP_HDR_SEQUENCE_ID);
    ptp->event = port == PTP_EVENT_PORT && ptp->type <= PTP_MSG_PDELAY_RESP;
    return true;
}

static const uint8_t ptp_wire_magic[8] = "\x1fwire\x15\x88\x02";

size_t ptp_wire_seal(uint8_t *buf, size_t len, int64_t when)
{
    if (icount_enabled()) {
        return len;
    }
    memcpy(buf + len, ptp_wire_magic, sizeof(ptp_wire_magic));
    stq_be_p(buf + len + sizeof(ptp_wire_magic),
             when - cpu_get_clock_offset());
    return len + PTP_WIRE_TRAILER_LEN;
}

size_t ptp_wire_open(const uint8_t *buf, size_t len, int64_t *when)
{
    const uint8_t *trailer = buf + len - PTP_WIRE_TRAILER_LEN;

    *when = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (len < sizeof(struct eth_header) + PTP_WIRE_TRAILER_LEN ||
        memcmp(trailer, ptp_wire_magic, sizeof(ptp_wire_magic))) {
        return len;
    }
    if (!icount_enabled()) {
        *when = ldq_be_p(trailer + sizeof(ptp_wire_magic)) +
                cpu_get_clock_offset();
    }
    return len - PTP_WIRE_TRAILER_LEN;
}

void ptp_timestamp_put(uint8_t *buf, PTPTime time)
{
    stw_be_p(buf, time.sec >> 32);
    stl_be_p(buf + 2, time.sec);
    stl_be_p(buf + 6, time.ns);
}
