/*
 * The messages of IEEE 1588-2019, as models of time stampers and instruments
 * need them
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_NET_PTP_MESSAGE_H
#define HW_NET_PTP_MESSAGE_H

#include "hw/net/ptp_model.h"
#include "net/net.h"

/* Annexes C and E: UDP destination ports, and an EtherType */
#define PTP_EVENT_PORT          319
#define PTP_GENERAL_PORT        320
#define ETH_P_PTP               0x88f7

/* messageType, table 36; the passage of those up to Pdelay_Resp is timed */
enum {
    PTP_MSG_SYNC = 0,
    PTP_MSG_DELAY_REQ = 1,
    PTP_MSG_PDELAY_REQ = 2,
    PTP_MSG_PDELAY_RESP = 3,
    PTP_MSG_FOLLOW_UP = 8,
    PTP_MSG_DELAY_RESP = 9,
    PTP_MSG_PDELAY_RESP_FOLLOW_UP = 10,
    PTP_MSG_ANNOUNCE = 11,
    PTP_MSG_SIGNALING = 12,
    PTP_MSG_MANAGEMENT = 13,
};

/* Offsets in the header common to all messages, table 35 */
#define PTP_HDR_LENGTH          2
#define PTP_HDR_DOMAIN          4
#define PTP_HDR_FLAGS           6
#define PTP_HDR_CORRECTION      8
#define PTP_HDR_SOURCE          20      /* sourcePortIdentity */
#define PTP_HDR_SEQUENCE_ID     30
#define PTP_HDR_CONTROL         32
#define PTP_HDR_LOG_INTERVAL    33
#define PTP_HDR_LEN             34

/* The two octets of flagField */
#define PTP_FLAG_TWO_STEP       0x0200
#define PTP_FLAGS_TIME          0x003c  /* PTP timescale, traceable, UTC known */

/* What follows: a Timestamp in most, 5.3.3 */
#define PTP_BODY                PTP_HDR_LEN
#define PTP_TIMESTAMP_LEN       10
#define PTP_EVENT_LEN           (PTP_BODY + PTP_TIMESTAMP_LEN)
#define PTP_PORT_IDENTITY_LEN   10
#define PTP_DELAY_RESP_LEN      (PTP_EVENT_LEN + PTP_PORT_IDENTITY_LEN)

/* An Announce, table 43 */
#define PTP_ANNOUNCE_UTC_OFFSET 44
#define PTP_ANNOUNCE_PRIORITY1  47
#define PTP_ANNOUNCE_CLASS      48
#define PTP_ANNOUNCE_ACCURACY   49
#define PTP_ANNOUNCE_VARIANCE   50
#define PTP_ANNOUNCE_PRIORITY2  52
#define PTP_ANNOUNCE_IDENTITY   53
#define PTP_ANNOUNCE_STEPS      61
#define PTP_ANNOUNCE_SOURCE     63
#define PTP_ANNOUNCE_LEN        64

#define VLAN_TAG_LEN            4

typedef enum PTPTransport {
    PTP_OVER_ETHERNET,
    PTP_OVER_UDP4,
    PTP_OVER_UDP6,
} PTPTransport;

typedef struct PTPFrame {
    PTPTransport transport;
    size_t header;          /* where the PTP header starts in the frame */
    size_t udp;             /* where the UDP header does, but on Ethernet */
    bool multicast;         /* the destination Ethernet address is */
    bool event;             /* an event message, whose passage is timed */
    uint8_t type;           /* messageType */
    uint8_t minor;          /* minorVersionPTP */
    uint16_t sequence_id;
} PTPFrame;

/*
 * Whether the Ethernet frame @buf is a PTP version 2 message, in Ethernet or
 * to UDP ports 319 and 320 over IPv4 or IPv6, and what of it matters to a
 * time stamper. Frames with a VLAN tag and IP packets with options or
 * extension headers are not looked into.
 */
bool ptp_frame_parse(const uint8_t *buf, size_t len, PTPFrame *ptp);

/*
 * The same, for a frame that may have a tag. A copy without it goes to @copy,
 * and its length to *@len: no more than @size bytes, as a PTP message is
 * short. *@vlan is -1 for no tag.
 */
bool ptp_frame_look(uint8_t *copy, size_t size, const uint8_t *buf,
                    size_t *len, PTPFrame *ptp, int *vlan);

/* Put a tag into @frame, which has room for it; the new length */
size_t vlan_tag(uint8_t *frame, size_t len, unsigned vlan);

/* Write @time as the Timestamp of a message */
void ptp_timestamp_put(uint8_t *buf, PTPTime time);

/* The portIdentity of a MAC address, with port number 1 */
void ptp_port_identity_put(uint8_t *buf, const MACAddr *mac);

/* controlField, for a messageType */
uint8_t ptp_control_field(uint8_t type);

#endif /* HW_NET_PTP_MESSAGE_H */
