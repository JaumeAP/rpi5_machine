/*
 * The messages of IEEE 1588-2019, as models of time stampers and instruments
 * need them
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/net/ptp_message.h"
#include "net/eth.h"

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

/* Take the VLAN tag off a copy of a frame; its VLAN, or -1 if it had none */
static int vlan_untag(uint8_t *frame, size_t *len)
{
    int vlan;

    if (*len < sizeof(struct eth_header) + VLAN_TAG_LEN ||
        lduw_be_p(frame + 12) != ETH_P_VLAN) {
        return -1;
    }
    vlan = lduw_be_p(frame + 14) & 0xfff;
    *len -= VLAN_TAG_LEN;
    memmove(frame + 12, frame + 12 + VLAN_TAG_LEN, *len - 12);
    return vlan;
}

bool ptp_frame_look(uint8_t *copy, size_t size, const uint8_t *buf,
                    size_t *len, PTPFrame *ptp, int *vlan)
{
    *len = MIN(*len, size);
    memcpy(copy, buf, *len);
    *vlan = vlan_untag(copy, len);
    return ptp_frame_parse(copy, *len, ptp);
}

size_t vlan_tag(uint8_t *frame, size_t len, unsigned vlan)
{
    memmove(frame + 12 + VLAN_TAG_LEN, frame + 12, len - 12);
    stw_be_p(frame + 12, ETH_P_VLAN);
    stw_be_p(frame + 14, vlan);
    return len + VLAN_TAG_LEN;
}

void ptp_timestamp_put(uint8_t *buf, PTPTime time)
{
    stw_be_p(buf, time.sec >> 32);
    stl_be_p(buf + 2, time.sec);
    stl_be_p(buf + 6, time.ns);
}

void ptp_port_identity_put(uint8_t *buf, const MACAddr *mac)
{
    memcpy(buf, mac->a, 3);
    buf[3] = 0xff;
    buf[4] = 0xfe;
    memcpy(buf + 5, mac->a + 3, 3);
    stw_be_p(buf + 8, 1);
}

uint8_t ptp_control_field(uint8_t type)
{
    switch (type) {
    case PTP_MSG_SYNC:
        return 0;
    case PTP_MSG_DELAY_REQ:
        return 1;
    case PTP_MSG_FOLLOW_UP:
        return 2;
    case PTP_MSG_DELAY_RESP:
        return 3;
    default:
        return 5;
    }
}
