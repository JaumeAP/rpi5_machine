/*
 * A recorder of the PTP messages on a guest's network
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 *  ptp-recorder,netdev=N,file=F  writes the PTP messages that pass to a file.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/instruments.h"
#include "hw/net/net_tap.h"
#include "hw/net/ptp_message.h"
#include "migration/vmstate.h"
#include "net/checksum.h"
#include "net/eth.h"

#define TYPE_PTP_RECORDER "ptp-recorder"
OBJECT_DECLARE_SIMPLE_TYPE(PTPRecorderState, PTP_RECORDER)

/* From a Sync to the Delay_Req that "ask" answers it with */
#define PTP_RECORDER_TURNAROUND_NS 100000

/*
 * A line for each message: the time it passed in nanoseconds, "to-guest" or
 * "from-guest", its type, domain, the sourcePortIdentity, the sequenceId, the
 * correctionField in nanoseconds and the timestamp in it; then, for an
 * Announce, who is grandmaster and how good; and the VLAN if it has a tag.
 *
 * "failed" is true once the file cannot be written to; it ends there.
 *
 * With "ask", it is a slave that has no clock: it answers each Sync of the
 * guest with a Delay_Req, whose time is in the file, as is the Delay_Resp.
 */
struct PTPRecorderState {
    DeviceState parent_obj;

    char *netdev;
    char *file_name;
    MACAddr mac;
    bool ask;

    NetTap *tap;
    HeldFrames requests;
    InstrumentLog log;
    uint16_t sequence;
};

static const char *const ptp_message_name[16] = {
    [PTP_MSG_SYNC] = "Sync",
    [PTP_MSG_DELAY_REQ] = "Delay_Req",
    [PTP_MSG_PDELAY_REQ] = "Pdelay_Req",
    [PTP_MSG_PDELAY_RESP] = "Pdelay_Resp",
    [PTP_MSG_FOLLOW_UP] = "Follow_Up",
    [PTP_MSG_DELAY_RESP] = "Delay_Resp",
    [PTP_MSG_PDELAY_RESP_FOLLOW_UP] = "Pdelay_Resp_Follow_Up",
    [PTP_MSG_ANNOUNCE] = "Announce",
    [PTP_MSG_SIGNALING] = "Signaling",
    [PTP_MSG_MANAGEMENT] = "Management",
};

static void ptp_recorder_write(PTPRecorderState *s, const uint8_t *ptp,
                               size_t len, int vlan, bool from_guest,
                               int64_t when)
{
    const char *name = ptp_message_name[ptp[0] & 0xf] ?: "reserved";
    g_autoptr(GString) line = g_string_new(NULL);

    g_string_append_printf(line, "%" PRId64 " %s %s %u "
                           "%016" PRIx64 "-%u %u %.3f",
                           when, from_guest ? "from-guest" : "to-guest", name,
                           ptp[PTP_HDR_DOMAIN],
                           ldq_be_p(ptp + PTP_HDR_SOURCE),
                           lduw_be_p(ptp + PTP_HDR_SOURCE + 8),
                           lduw_be_p(ptp + PTP_HDR_SEQUENCE_ID),
                           (int64_t)ldq_be_p(ptp + PTP_HDR_CORRECTION) /
                           65536.0);
    if (len >= PTP_EVENT_LEN && (ptp[0] & 0xf) < PTP_MSG_SIGNALING) {
        g_string_append_printf(line, " %" PRIu64 ".%09u",
                               (uint64_t)lduw_be_p(ptp + PTP_BODY) << 32 |
                               ldl_be_p(ptp + PTP_BODY + 2),
                               ldl_be_p(ptp + PTP_BODY + 6));
    } else {
        g_string_append(line, " -");
    }
    if ((ptp[0] & 0xf) == PTP_MSG_ANNOUNCE && len >= PTP_ANNOUNCE_LEN) {
        g_string_append_printf(line, " grandmaster=%016" PRIx64
                               " priority1=%u class=%u priority2=%u steps=%u",
                               ldq_be_p(ptp + PTP_ANNOUNCE_IDENTITY),
                               ptp[PTP_ANNOUNCE_PRIORITY1],
                               ptp[PTP_ANNOUNCE_CLASS],
                               ptp[PTP_ANNOUNCE_PRIORITY2],
                               lduw_be_p(ptp + PTP_ANNOUNCE_STEPS));
    }
    if (vlan >= 0) {
        g_string_append_printf(line, " vlan=%d", vlan);
    }

    instrument_log_printf(&s->log, "%s\n", line->str);
}

/* Turn a Sync of the guest into a Delay_Req that answers it, and send that */
static void ptp_recorder_ask(PTPRecorderState *s, uint8_t *frame, size_t len,
                             const PTPFrame *parsed, int vlan, int64_t when)
{
    uint8_t *ptp = frame + parsed->header;

    memcpy(frame + 6, s->mac.a, 6);
    if (parsed->udp) {
        /* 192.0.2.2 */
        stl_be_p(frame + sizeof(struct eth_header) + 12, 0xc0000202);
    }
    ptp[0] = PTP_MSG_DELAY_REQ;
    stw_be_p(ptp + PTP_HDR_LENGTH, PTP_EVENT_LEN);
    stw_be_p(ptp + PTP_HDR_FLAGS, 0);
    stq_be_p(ptp + PTP_HDR_CORRECTION, 0);
    ptp_port_identity_put(ptp + PTP_HDR_SOURCE, &s->mac);
    stw_be_p(ptp + PTP_HDR_SEQUENCE_ID, s->sequence++);
    ptp[PTP_HDR_CONTROL] = ptp_control_field(PTP_MSG_DELAY_REQ);
    ptp[PTP_HDR_LOG_INTERVAL] = 0x7f;
    memset(ptp + PTP_BODY, 0, PTP_TIMESTAMP_LEN);
    net_checksum_calculate(frame, len, CSUM_ALL);

    when += PTP_RECORDER_TURNAROUND_NS;
    ptp_recorder_write(s, ptp, PTP_EVENT_LEN, vlan, false, when);
    if (vlan >= 0) {
        len = vlan_tag(frame, len, vlan);
    }
    held_frames_add(&s->requests, frame, len, false, when);
}

static bool ptp_recorder_frame(void *opaque, const uint8_t *buf, size_t len,
                               bool from_guest, int64_t when)
{
    PTPRecorderState *s = opaque;
    uint8_t copy[256 + VLAN_TAG_LEN];
    PTPFrame parsed;
    int vlan;

    if (!ptp_frame_look(copy, 256, buf, &len, &parsed, &vlan)) {
        return false;
    }
    ptp_recorder_write(s, copy + parsed.header, len - parsed.header, vlan,
                       from_guest, when);
    if (s->ask && from_guest && parsed.type == PTP_MSG_SYNC &&
        parsed.transport != PTP_OVER_UDP6 &&
        len >= parsed.header + PTP_EVENT_LEN) {
        ptp_recorder_ask(s, copy, len, &parsed, vlan, when);
    }
    return false;
}

static void ptp_recorder_realize(DeviceState *dev, Error **errp)
{
    PTPRecorderState *s = PTP_RECORDER(dev);
    MACAddr unset = { };

    if (!memcmp(&s->mac, &unset, sizeof(unset))) {
        s->mac = (MACAddr) { .a = { 0x02, 0x00, 0x00, 0x15, 0x88, 0x02 } };
    }
    if (!instrument_log_open(&s->log, TYPE_PTP_RECORDER, s->file_name, errp)) {
        return;
    }
    s->tap = net_tap_new(dev, s->netdev, NET_TAP_NEAR_GUEST, ptp_recorder_frame,
                         errp);
    if (!s->tap) {
        instrument_log_close(&s->log);
        return;
    }
    instrument_check_time(TYPE_PTP_RECORDER);
    held_frames_init(&s->requests, s->tap);
}

static void ptp_recorder_unrealize(DeviceState *dev)
{
    PTPRecorderState *s = PTP_RECORDER(dev);

    held_frames_cleanup(&s->requests);
    net_tap_free(s->tap);
    instrument_log_close(&s->log);
}

static bool ptp_recorder_get_failed(Object *obj, Error **errp)
{
    return PTP_RECORDER(obj)->log.failed;
}

static const Property ptp_recorder_properties[] = {
    DEFINE_PROP_STRING("netdev", PTPRecorderState, netdev),
    DEFINE_PROP_STRING("file", PTPRecorderState, file_name),
    DEFINE_PROP_MACADDR("mac", PTPRecorderState, mac),
    DEFINE_PROP_BOOL("ask", PTPRecorderState, ask, false),
};

static const VMStateDescription vmstate_ptp_recorder = {
    .name = TYPE_PTP_RECORDER,
    .unmigratable = 1,
};

static void ptp_recorder_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Recorder of the PTP messages on a guest's network";
    dc->realize = ptp_recorder_realize;
    dc->unrealize = ptp_recorder_unrealize;
    dc->vmsd = &vmstate_ptp_recorder;
    device_class_set_props(dc, ptp_recorder_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    object_class_property_add_bool(klass, "failed", ptp_recorder_get_failed,
                                   NULL);
}

static const TypeInfo ptp_recorder_types[] = {
    {
        .name           = TYPE_PTP_RECORDER,
        .parent         = TYPE_DEVICE,
        .instance_size  = sizeof(PTPRecorderState),
        .class_init     = ptp_recorder_class_init,
    },
};

DEFINE_TYPES(ptp_recorder_types)
