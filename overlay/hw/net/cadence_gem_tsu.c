/*
 * Cadence GEM: the IEEE 1588 time stamp unit's clock, and which frames a
 * descriptor time stamp mode covers
 *
 * The registers and the descriptors are cadence_gem.c's.
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "qemu/timer.h"
#include "hw/net/cadence_gem_tsu.h"
#include "net/eth.h"

unsigned gem_ts_class(const uint8_t *buf, size_t len)
{
    size_t l3 = ETH_HLEN, l4;
    uint16_t type, port;
    uint8_t proto;

    if (len < ETH_HLEN) {
        return GEM_TSMODE_ALL;
    }
    type = lduw_be_p(buf + 12);
    if (type == ETH_P_VLAN && len >= l3 + 4) {
        type = lduw_be_p(buf + l3 + 2);
        l3 += 4;
    }
    if (type == 0x88f7 && len > l3) {
        /* PTP over Ethernet: message types below 8 are events */
        return (buf[l3] & 0xf) < 8 ? GEM_TSMODE_PTP_EVENT : GEM_TSMODE_PTP;
    }
    if (type == ETH_P_IP && len >= l3 + 20) {
        proto = buf[l3 + 9];
        l4 = l3 + (buf[l3] & 0xf) * 4;
    } else if (type == ETH_P_IPV6 && len >= l3 + 40) {
        proto = buf[l3 + 6];
        l4 = l3 + 40;
    } else {
        return GEM_TSMODE_ALL;
    }
    if (proto != IP_PROTO_UDP || len < l4 + 4) {
        return GEM_TSMODE_ALL;
    }
    port = lduw_be_p(buf + l4 + 2);
    return port == 319 ? GEM_TSMODE_PTP_EVENT :
           port == 320 ? GEM_TSMODE_PTP : GEM_TSMODE_ALL;
}

void gem_tsu_reset(CadenceGEMTSU *t)
{
    t->sec = 0;
    t->nsec = 0;
    t->anchor = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    t->incr = 0;
}

void gem_tsu_get(const CadenceGEMTSU *t, uint64_t *sec, uint32_t *nsec)
{
    int64_t elapsed = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - t->anchor;
    /* The increment that keeps step with the virtual clock */
    uint32_t nominal = (NANOSECONDS_PER_SECOND << 24) / t->clk_hz;
    uint64_t ns = t->nsec + muldiv64(elapsed, t->incr, nominal);

    *sec = t->sec + ns / NANOSECONDS_PER_SECOND;
    *nsec = ns % NANOSECONDS_PER_SECOND;
}

void gem_tsu_rebase(CadenceGEMTSU *t)
{
    gem_tsu_get(t, &t->sec, &t->nsec);
    t->anchor = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

void gem_tsu_adjust(CadenceGEMTSU *t, uint32_t val)
{
    int64_t ns = val & MAKE_64BIT_MASK(0, 30);

    gem_tsu_rebase(t);
    ns = (int64_t)t->nsec + (val & BIT(31) ? -ns : ns);
    while (ns < 0) {
        ns += NANOSECONDS_PER_SECOND;
        t->sec--;
    }
    t->sec += ns / NANOSECONDS_PER_SECOND;
    t->nsec = ns % NANOSECONDS_PER_SECOND;
}
