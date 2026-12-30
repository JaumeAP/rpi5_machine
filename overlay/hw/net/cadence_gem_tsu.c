/*
 * Time stamp unit of the Cadence GEM
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A timer of 48 bits of seconds and 30 of nanoseconds that adds, on each
 * cycle of its clock, an increment of whole nanoseconds and 2^-24ths.
 *
 * Sources: the GEM's registers in the Zynq UltraScale+ register reference
 * (UG1087), and Linux's drivers/net/ethernet/cadence/macb.h and macb_ptp.c
 * (raspberrypi/linux rpi-6.18.y) for what software expects of them.
 *
 * Unverified (PLAN.md P43): that the comparison is of the upper 22 bits of
 * the nanoseconds and that it fires once, on reaching the value, and that
 * the nanoseconds carry into the seconds after a write past 10^9.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "hw/core/registerfields.h"
#include "hw/net/cadence_gem_tsu.h"
#include "net/eth.h"

REG32(TSU_CMP_NS,               0x0dc)
REG32(TSU_CMP_SEC,              0x0e0)
REG32(TSU_CMP_SEC_HI,           0x0e4)
/* The upper 16 bits of the seconds of the event registers */
REG32(TSU_EVENT_HI,             0x0e8)
REG32(TSU_EVENT_HI_LAST,        0x0f4)
REG32(TSU_INCR_SUB_NS,          0x1bc)
    FIELD(TSU_INCR_SUB_NS, HIGH, 0, 16)
    FIELD(TSU_INCR_SUB_NS, LOW, 24, 8)
REG32(TSU_SEC_HI,               0x1c0)
REG32(TSU_SEC,                  0x1d0)
REG32(TSU_NS,                   0x1d4)
REG32(TSU_ADJUST,               0x1d8)
    FIELD(TSU_ADJUST, NS, 0, 30)
    FIELD(TSU_ADJUST, SUBTRACT, 31, 1)
REG32(TSU_INCR,                 0x1dc)
    FIELD(TSU_INCR, NS, 0, 8)
    FIELD(TSU_INCR, ALT_NS, 8, 8)
    FIELD(TSU_INCR, ALT_COUNT, 16, 8)
/* The seconds and nanoseconds of each event */
REG32(TSU_EVENT,                0x1e0)
REG32(TSU_EVENT_LAST,           0x1fc)

#define TSU_NS_BITS             30
#define TSU_CMP_NS_SHIFT        8

/* ISR */
#define ISR_COMPARE             BIT(29)
#define ISR_SECOND              BIT(26)

/* For the message types up to Pdelay_Resp, transmitted and received */
static const struct {
    uint32_t isr;
    uint8_t event;
} gem_tsu_events[2][4] = {
    { { BIT(19), 1 }, { BIT(18), 1 }, { BIT(22), 3 }, { BIT(23), 3 } },
    { { BIT(21), 0 }, { BIT(20), 0 }, { BIT(24), 2 }, { BIT(25), 2 } },
};

static int64_t gem_tsu_now(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static PTPTime gem_tsu_compared(CadenceGEMTSU *tsu)
{
    return (PTPTime) {
        .sec = (uint64_t)tsu->cmp[2] << 32 | tsu->cmp[1],
        .ns = tsu->cmp[0] << TSU_CMP_NS_SHIFT,
    };
}

/* Be back at the next moment that an enabled interrupt depends on */
static void gem_tsu_arm(CadenceGEMTSU *tsu)
{
    PTPTime now = ptp_clock_get(&tsu->clock, gem_tsu_now());
    PTPTime compared = gem_tsu_compared(tsu);
    int64_t next;

    tsu->compare_due = INT64_MAX;
    if ((tsu->enabled & ISR_COMPARE) && ptp_time_cmp(compared, now) > 0) {
        tsu->compare_due = ptp_clock_when(&tsu->clock, compared);
    }
    tsu->second_due = INT64_MAX;
    if (tsu->enabled & ISR_SECOND) {
        tsu->second_due = ptp_clock_when(&tsu->clock,
                                         (PTPTime) { .sec = now.sec + 1 });
    }
    next = MIN(tsu->compare_due, tsu->second_due);
    if (next == INT64_MAX) {
        timer_del(tsu->timer);
    } else {
        timer_mod(tsu->timer, next);
    }
}

/*
 * Give the interrupts whose moment has come: before anything that changes
 * what they depend on, as the timer may be late
 */
static void gem_tsu_deliver(CadenceGEMTSU *tsu)
{
    int64_t now = gem_tsu_now();
    uint32_t isr = 0;

    if (now >= tsu->compare_due) {
        tsu->compare_due = INT64_MAX;
        isr |= ISR_COMPARE;
    }
    if (now >= tsu->second_due) {
        tsu->second_due = INT64_MAX;
        isr |= ISR_SECOND;
    }
    if (isr) {
        tsu->interrupt(tsu->opaque, isr);
    }
}

static void gem_tsu_tick(void *opaque)
{
    CadenceGEMTSU *tsu = opaque;

    gem_tsu_deliver(tsu);
    gem_tsu_arm(tsu);
}

void gem_tsu_enable(CadenceGEMTSU *tsu, uint32_t isr)
{
    isr &= ISR_COMPARE | ISR_SECOND;
    if (tsu->enabled != isr) {
        gem_tsu_deliver(tsu);
        tsu->enabled = isr;
        gem_tsu_arm(tsu);
    }
}

void gem_tsu_set_error(CadenceGEMTSU *tsu, int64_t ppt)
{
    gem_tsu_deliver(tsu);
    tsu->error_ppt = ppt;
    ptp_clock_set_oscillator(&tsu->clock, gem_tsu_now(), tsu->hz, ppt);
    gem_tsu_arm(tsu);
}

unsigned gem_ts_class(const uint8_t *buf, size_t len)
{
    size_t l3 = ETH_HLEN, l4;
    uint16_t type, port;
    uint8_t proto;

    if (len < ETH_HLEN) {
        return GEM_BD_TS_ALL;
    }
    type = lduw_be_p(buf + 12);
    if (type == ETH_P_VLAN && len >= l3 + 4) {
        type = lduw_be_p(buf + l3 + 2);
        l3 += 4;
    }
    if (type == ETH_P_PTP && len > l3) {
        /* PTP over Ethernet: message types below 8 are events */
        return (buf[l3] & 0xf) < 8 ? GEM_BD_TS_PTP_EVENT : GEM_BD_TS_PTP;
    }
    if (type == ETH_P_IP && len >= l3 + 20) {
        proto = buf[l3 + 9];
        l4 = l3 + (buf[l3] & 0xf) * 4;
    } else if (type == ETH_P_IPV6 && len >= l3 + 40) {
        proto = buf[l3 + 6];
        l4 = l3 + 40;
    } else {
        return GEM_BD_TS_ALL;
    }
    if (proto != IP_PROTO_UDP || len < l4 + 4) {
        return GEM_BD_TS_ALL;
    }
    port = lduw_be_p(buf + l4 + 2);
    return port == PTP_EVENT_PORT ? GEM_BD_TS_PTP_EVENT :
           port == PTP_GENERAL_PORT ? GEM_BD_TS_PTP : GEM_BD_TS_ALL;
}

bool gem_tsu_has_reg(uint32_t offset)
{
    switch (offset) {
    case A_TSU_CMP_NS ... A_TSU_EVENT_HI_LAST:
    case A_TSU_INCR_SUB_NS:
    case A_TSU_SEC_HI:
    case A_TSU_SEC ... A_TSU_EVENT_LAST:
        return true;
    default:
        return false;
    }
}

uint32_t gem_tsu_read(CadenceGEMTSU *tsu, uint32_t offset)
{
    PTPTime now = ptp_clock_get(&tsu->clock, gem_tsu_now());
    const PTPTime *event;

    switch (offset) {
    case A_TSU_CMP_NS ... A_TSU_CMP_SEC_HI:
        return tsu->cmp[(offset - A_TSU_CMP_NS) / 4];
    case A_TSU_EVENT_HI ... A_TSU_EVENT_HI_LAST:
        return extract64(tsu->event[(offset - A_TSU_EVENT_HI) / 4].sec, 32, 16);
    case A_TSU_INCR_SUB_NS:
        return tsu->incr_sub_ns;
    case A_TSU_SEC_HI:
        return extract64(now.sec, 32, 16);
    case A_TSU_SEC:
        return now.sec;
    case A_TSU_NS:
        return now.ns;
    case A_TSU_INCR:
        return tsu->incr;
    case A_TSU_EVENT ... A_TSU_EVENT_LAST:
        event = &tsu->event[(offset - A_TSU_EVENT) / 8];
        return offset & 4 ? event->ns : event->sec;
    default:
        return 0;               /* TSU_ADJUST only acts */
    }
}

void gem_tsu_write(CadenceGEMTSU *tsu, uint32_t offset, uint32_t value)
{
    int64_t now = gem_tsu_now();
    PTPTime time = ptp_clock_get(&tsu->clock, now);
    uint32_t sub_ns;

    gem_tsu_deliver(tsu);
    switch (offset) {
    case A_TSU_CMP_NS:
        tsu->cmp[0] = extract32(value, 0, TSU_NS_BITS - TSU_CMP_NS_SHIFT);
        break;
    case A_TSU_CMP_SEC:
        tsu->cmp[1] = value;
        break;
    case A_TSU_CMP_SEC_HI:
        tsu->cmp[2] = extract32(value, 0, 16);
        break;
    case A_TSU_INCR_SUB_NS:
        /* In force from the next write of TSU_INCR */
        tsu->incr_sub_ns = value & (R_TSU_INCR_SUB_NS_HIGH_MASK |
                                    R_TSU_INCR_SUB_NS_LOW_MASK);
        return;
    case A_TSU_SEC_HI:
        time.sec = deposit64(time.sec, 32, 16, value);
        ptp_clock_set_time(&tsu->clock, now, time);
        break;
    case A_TSU_SEC:
        time.sec = deposit64(time.sec, 0, 32, value);
        ptp_clock_set_time(&tsu->clock, now, time);
        break;
    case A_TSU_NS:
        time.ns = extract32(value, 0, TSU_NS_BITS);
        time.frac = 0;
        ptp_clock_set_time(&tsu->clock, now, time);
        break;
    case A_TSU_ADJUST:
        ptp_clock_step(&tsu->clock, now,
                       FIELD_EX32(value, TSU_ADJUST, SUBTRACT)
                       ? -(int64_t)FIELD_EX32(value, TSU_ADJUST, NS)
                       : FIELD_EX32(value, TSU_ADJUST, NS));
        break;
    case A_TSU_INCR:
        if (FIELD_EX32(value, TSU_INCR, ALT_COUNT)) {
            qemu_log_mask(LOG_UNIMP, "%s: alternative increment\n", __func__);
        }
        tsu->incr = extract32(value, 0, 24);
        sub_ns = FIELD_EX32(tsu->incr_sub_ns, TSU_INCR_SUB_NS, HIGH) << 8 |
                 FIELD_EX32(tsu->incr_sub_ns, TSU_INCR_SUB_NS, LOW);
        ptp_clock_set_increment(&tsu->clock, now,
            (uint64_t)FIELD_EX32(value, TSU_INCR, NS) << 32 |
            (uint64_t)sub_ns << 8);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: write to read-only register 0x%03"
                      PRIx32 "\n", __func__, offset);
        return;
    }
    gem_tsu_arm(tsu);
}

void gem_tsu_event(CadenceGEMTSU *tsu, const PTPFrame *ptp, int64_t when,
                   bool transmitted)
{
    if (!ptp->event) {
        return;
    }
    tsu->event[gem_tsu_events[transmitted][ptp->type].event] =
        ptp_clock_get(&tsu->clock, when);
    tsu->interrupt(tsu->opaque, gem_tsu_events[transmitted][ptp->type].isr);
}

void gem_tsu_init(CadenceGEMTSU *tsu, uint32_t hz,
                  void (*interrupt)(void *opaque, uint32_t isr), void *opaque)
{
    tsu->hz = hz;
    tsu->interrupt = interrupt;
    tsu->opaque = opaque;
    tsu->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, gem_tsu_tick, tsu);
}

void gem_tsu_finalize(CadenceGEMTSU *tsu)
{
    timer_free(tsu->timer);
}

void gem_tsu_reset(CadenceGEMTSU *tsu)
{
    int64_t now = gem_tsu_now();

    memset(tsu->event, 0, sizeof(tsu->event));
    memset(tsu->cmp, 0, sizeof(tsu->cmp));
    tsu->incr = 0;
    tsu->incr_sub_ns = 0;
    tsu->enabled = 0;
    tsu->compare_due = INT64_MAX;
    tsu->second_due = INT64_MAX;
    ptp_clock_reset(&tsu->clock, now);
    ptp_clock_set_oscillator(&tsu->clock, now, tsu->hz, tsu->error_ppt);
    timer_del(tsu->timer);
}

const VMStateDescription vmstate_gem_tsu = {
    .name = "cadence_gem_tsu",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(clock, CadenceGEMTSU, 1, vmstate_ptp_clock, PTPClock),
        VMSTATE_STRUCT_ARRAY(event, CadenceGEMTSU, GEM_TSU_NUM_EVENTS, 1,
                             vmstate_ptp_time, PTPTime),
        VMSTATE_INT64(error_ppt, CadenceGEMTSU),
        VMSTATE_UINT32(incr, CadenceGEMTSU),
        VMSTATE_UINT32(incr_sub_ns, CadenceGEMTSU),
        VMSTATE_UINT32_ARRAY(cmp, CadenceGEMTSU, 3),
        VMSTATE_UINT32(enabled, CadenceGEMTSU),
        VMSTATE_INT64(compare_due, CadenceGEMTSU),
        VMSTATE_INT64(second_due, CadenceGEMTSU),
        VMSTATE_TIMER_PTR(timer, CadenceGEMTSU),
        VMSTATE_END_OF_LIST()
    }
};
