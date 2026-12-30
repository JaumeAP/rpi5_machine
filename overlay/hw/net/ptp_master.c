/*
 * A PTP grandmaster on a guest's network
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 *  ptp-master,netdev=N         a grandmaster (IEEE 1588-2019, end-to-end),
 *                              with the errors its properties give its clock.
 *
 * All masters are at the end of the cable, and the other instruments between
 * them and the guest.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qapi/error.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "qapi/visitor.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/instruments.h"
#include "hw/net/net_tap.h"
#include "hw/net/ptp_message.h"
#include "migration/vmstate.h"
#include "net/checksum.h"
#include "net/eth.h"

#define MIN_FRAME_LEN           60
#define UDP4_HDRS               (sizeof(struct eth_header) + 20 + 8)
#define MAX_PTP_FRAME           (UDP4_HDRS + VLAN_TAG_LEN + PTP_ANNOUNCE_LEN)

#define TYPE_PTP_MASTER "ptp-master"
OBJECT_DECLARE_SIMPLE_TYPE(PTPMasterState, PTP_MASTER)

/* Long enough to be after the Sync, short as those of a hardware master */
#define PTP_MASTER_TURNAROUND_NS 100000

/* Of its oscillator; what it is has no effect but the granularity, 8 ns */
#define PTP_MASTER_HZ           125000000

/*
 * It is always master: it does not listen to Announce messages, and stops
 * only when "enabled" is off. Its clock starts at "time" seconds of TAI and
 * "time-ns" nanoseconds, and has an error of "error-ppt" parts in 10^12, to
 * which a random walk adds a step of standard deviation "wander-ppt" over a
 * second. Writing "step-ns" makes it jump. "mac" also makes its
 * clockIdentity. "transport" is "udp4" or "l2"; "vlan", if not 0, tags what
 * it sends, and it then hears only what has that tag. With "minor-version" 1
 * its messages are of IEEE 1588-2019, with 0 they look like those of 2008.
 */
struct PTPMasterState {
    DeviceState parent_obj;

    char *netdev;
    MACAddr mac;
    char *ip_text;
    char *transport;
    uint16_t vlan;
    uint8_t domain;
    uint8_t priority1;
    uint8_t priority2;
    uint8_t clock_class;
    uint8_t clock_accuracy;
    uint8_t time_source;
    uint8_t minor_version;
    int32_t log_sync;
    int32_t log_announce;
    int32_t log_delay_req;
    bool one_step;
    uint64_t time_sec;
    uint32_t time_ns;
    int64_t error_ppt;
    uint32_t wander_ppt;
    uint64_t seed;
    bool enabled;

    NetTap *tap;
    HeldFrames answers;
    in_addr_t ip;
    bool udp;
    QEMUTimer *sync_timer;
    QEMUTimer *announce_timer;
    int64_t sync_due;
    int64_t announce_due;
    uint16_t sync_sequence;
    uint16_t announce_sequence;
    Noise noise;
    double walk;                /* what wander has made of the error, ppt */
    PTPClock clock;
    int64_t set_at;             /* the clock's last change */
    uint64_t sent_syncs;
    uint64_t answered;
};

/* Changes come from timers, with their own time, and from the monitor, now */
static int64_t ptp_master_change(PTPMasterState *s, int64_t when)
{
    s->set_at = MAX(s->set_at, when);
    return s->set_at;
}

static void ptp_master_set_frequency(PTPMasterState *s, int64_t when)
{
    int64_t ppt = s->error_ppt + llrint(s->walk);

    ppt = MIN(MAX(ppt, -PTP_CLOCK_MAX_ERROR_PPT), PTP_CLOCK_MAX_ERROR_PPT);
    ptp_clock_set_oscillator(&s->clock, ptp_master_change(s, when),
                             PTP_MASTER_HZ, ppt);
}

/* Start a message in @frame; its PTP header, with the body all zero */
static uint8_t *ptp_master_message(PTPMasterState *s, uint8_t *frame,
                                   uint8_t type, uint16_t sequence,
                                   int8_t log_interval, size_t len)
{
    static const uint8_t l2_group[6] = { 0x01, 0x1b, 0x19, 0, 0, 0 };
    static const uint8_t udp_group[6] = { 0x01, 0x00, 0x5e, 0, 0x01, 0x81 };
    uint8_t *ip = frame + sizeof(struct eth_header);
    uint8_t *udp = ip + 20;
    uint8_t *ptp = s->udp ? udp + 8 : ip;

    memset(frame, 0, MAX_PTP_FRAME);
    memcpy(frame, s->udp ? udp_group : l2_group, 6);
    memcpy(frame + 6, s->mac.a, 6);
    stw_be_p(frame + 12, s->udp ? ETH_P_IP : ETH_P_PTP);
    if (s->udp) {
        uint16_t port = type <= PTP_MSG_PDELAY_RESP ? PTP_EVENT_PORT
                                                    : PTP_GENERAL_PORT;

        ip[0] = 0x45;
        stw_be_p(ip + 2, 20 + 8 + len);
        ip[8] = 1;                              /* time to live */
        ip[9] = IP_PROTO_UDP;
        memcpy(ip + 12, &s->ip, 4);
        stl_be_p(ip + 16, 0xe0000181);          /* 224.0.1.129 */
        stw_be_p(udp, port);
        stw_be_p(udp + 2, port);
        stw_be_p(udp + 4, 8 + len);
    }

    ptp[0] = type;
    ptp[1] = s->minor_version << 4 | 2;
    stw_be_p(ptp + PTP_HDR_LENGTH, len);
    ptp[PTP_HDR_DOMAIN] = s->domain;
    ptp_port_identity_put(ptp + PTP_HDR_SOURCE, &s->mac);
    stw_be_p(ptp + PTP_HDR_SEQUENCE_ID, sequence);
    ptp[PTP_HDR_CONTROL] = ptp_control_field(type);
    ptp[PTP_HDR_LOG_INTERVAL] = log_interval;
    return ptp;
}

/* Finish the message at @ptp in @frame; the length of that */
static size_t ptp_master_finish(PTPMasterState *s, uint8_t *frame,
                                const uint8_t *ptp)
{
    size_t len = ptp - frame + lduw_be_p(ptp + PTP_HDR_LENGTH);

    net_checksum_calculate(frame, len, CSUM_ALL);
    if (s->vlan) {
        len = vlan_tag(frame, len, s->vlan);
    }
    return MAX(len, MIN_FRAME_LEN);
}

/* A timestamp has whole nanoseconds, and correctionField the rest */
static void ptp_master_put_time(uint8_t *ptp, PTPTime time, int64_t correction)
{
    ptp_timestamp_put(ptp + PTP_BODY, time);
    stq_be_p(ptp + PTP_HDR_CORRECTION, correction);
}

static void ptp_master_sync(void *opaque)
{
    PTPMasterState *s = opaque;
    int64_t interval = s->log_sync < 0 ? NANOSECONDS_PER_SECOND >> -s->log_sync
                                       : NANOSECONDS_PER_SECOND << s->log_sync;
    int64_t when = s->sync_due;
    PTPTime time = ptp_clock_get(&s->clock, when);
    uint8_t frame[MAX_PTP_FRAME];
    uint8_t *ptp;

    s->sync_due += interval;
    timer_mod(s->sync_timer, s->sync_due);

    if (s->enabled) {
        ptp = ptp_master_message(s, frame, PTP_MSG_SYNC, s->sync_sequence,
                                 s->log_sync, PTP_EVENT_LEN);
        if (s->one_step) {
            ptp_master_put_time(ptp, time, time.frac >> 16);
        } else {
            stw_be_p(ptp + PTP_HDR_FLAGS, PTP_FLAG_TWO_STEP);
        }
        net_tap_send(s->tap, frame, ptp_master_finish(s, frame, ptp), false,
                     when);
        if (!s->one_step) {
            ptp = ptp_master_message(s, frame, PTP_MSG_FOLLOW_UP,
                                     s->sync_sequence, s->log_sync,
                                     PTP_EVENT_LEN);
            ptp_master_put_time(ptp, time, time.frac >> 16);
            held_frames_add(&s->answers, frame,
                            ptp_master_finish(s, frame, ptp), false,
                            when + PTP_MASTER_TURNAROUND_NS);
        }
        s->sync_sequence++;
        s->sent_syncs++;
    }

    if (s->wander_ppt) {
        s->walk += noise_normal(&s->noise) * s->wander_ppt *
                   sqrt((double)interval / NANOSECONDS_PER_SECOND);
        ptp_master_set_frequency(s, when);
    }
}

static void ptp_master_announce(void *opaque)
{
    PTPMasterState *s = opaque;
    int64_t when = s->announce_due;
    uint8_t frame[MAX_PTP_FRAME];
    uint8_t *ptp;

    s->announce_due += s->log_announce < 0
                       ? NANOSECONDS_PER_SECOND >> -s->log_announce
                       : NANOSECONDS_PER_SECOND << s->log_announce;
    timer_mod(s->announce_timer, s->announce_due);
    if (!s->enabled) {
        return;
    }

    ptp = ptp_master_message(s, frame, PTP_MSG_ANNOUNCE,
                             s->announce_sequence++, s->log_announce,
                             PTP_ANNOUNCE_LEN);
    stw_be_p(ptp + PTP_HDR_FLAGS, PTP_FLAGS_TIME);
    stw_be_p(ptp + PTP_ANNOUNCE_UTC_OFFSET, 37);
    ptp[PTP_ANNOUNCE_PRIORITY1] = s->priority1;
    ptp[PTP_ANNOUNCE_CLASS] = s->clock_class;
    ptp[PTP_ANNOUNCE_ACCURACY] = s->clock_accuracy;
    stw_be_p(ptp + PTP_ANNOUNCE_VARIANCE, 0x4e5d);
    ptp[PTP_ANNOUNCE_PRIORITY2] = s->priority2;
    /* The first part of the port's identity is the clock's */
    memcpy(ptp + PTP_ANNOUNCE_IDENTITY, ptp + PTP_HDR_SOURCE, 8);
    ptp[PTP_ANNOUNCE_SOURCE] = s->time_source;
    net_tap_send(s->tap, frame, ptp_master_finish(s, frame, ptp), false, when);
}

static bool ptp_master_frame(void *opaque, const uint8_t *buf, size_t len,
                             bool from_guest, int64_t when)
{
    PTPMasterState *s = opaque;
    PTPTime time = ptp_clock_get(&s->clock, when);
    uint8_t copy[256], frame[MAX_PTP_FRAME];
    const uint8_t *request;
    PTPFrame parsed;
    uint8_t *ptp;
    int vlan;

    if (!from_guest || !s->enabled ||
        !ptp_frame_look(copy, sizeof(copy), buf, &len, &parsed, &vlan)) {
        return false;
    }
    request = copy + parsed.header;
    if (parsed.type != PTP_MSG_DELAY_REQ || !parsed.event ||
        request[PTP_HDR_DOMAIN] != s->domain || MAX(vlan, 0) != s->vlan ||
        parsed.transport != (s->udp ? PTP_OVER_UDP4 : PTP_OVER_ETHERNET)) {
        return false;
    }

    /* Clause 11.3.2: the correction of the request, less the fraction */
    ptp = ptp_master_message(s, frame, PTP_MSG_DELAY_RESP, parsed.sequence_id,
                             s->log_delay_req, PTP_DELAY_RESP_LEN);
    ptp_master_put_time(ptp, time,
                        (int64_t)ldq_be_p(request + PTP_HDR_CORRECTION) -
                        (time.frac >> 16));
    memcpy(ptp + PTP_EVENT_LEN, request + PTP_HDR_SOURCE,
           PTP_PORT_IDENTITY_LEN);
    held_frames_add(&s->answers, frame, ptp_master_finish(s, frame, ptp), false,
                    when + PTP_MASTER_TURNAROUND_NS);
    s->answered++;
    return false;
}

static void ptp_master_realize(DeviceState *dev, Error **errp)
{
    PTPMasterState *s = PTP_MASTER(dev);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    MACAddr unset = { };

    if (!memcmp(&s->mac, &unset, sizeof(unset))) {
        s->mac = (MACAddr) { .a = { 0x02, 0x00, 0x00, 0x15, 0x88, 0x01 } };
    }
    s->udp = !s->transport || g_str_equal(s->transport, "udp4");
    if (!s->udp && !g_str_equal(s->transport, "l2")) {
        error_setg(errp, "a transport is udp4 or l2, not '%s'", s->transport);
        return;
    }
    if (inet_pton(AF_INET, s->ip_text ?: "192.0.2.1", &s->ip) != 1) {
        error_setg(errp, "'%s' is not an IPv4 address", s->ip_text);
        return;
    }
    if (s->vlan > 4094 || s->minor_version > 1) {
        error_setg(errp, "a vlan is up to 4094, and a minor-version 0 or 1");
        return;
    }
    if (ABS(s->log_sync) > 7 || ABS(s->log_announce) > 7 ||
        ABS(s->log_delay_req) > 7) {
        error_setg(errp, "intervals are of 2^-7 to 2^7 seconds");
        return;
    }
    if (s->time_ns >= NANOSECONDS_PER_SECOND || s->time_sec >> 48) {
        error_setg(errp, "the time does not fit in a PTP timestamp");
        return;
    }
    s->tap = net_tap_new(dev, s->netdev, NET_TAP_FAR_END, ptp_master_frame,
                         errp);
    if (!s->tap) {
        return;
    }
    instrument_check_time(TYPE_PTP_MASTER);

    s->noise = s->seed;
    ptp_clock_reset(&s->clock, now);
    ptp_clock_set_time(&s->clock, now,
                       (PTPTime) { .sec = s->time_sec, .ns = s->time_ns });
    ptp_clock_set_increment(&s->clock, now,
                            (uint64_t)NANOSECONDS_PER_SECOND / PTP_MASTER_HZ
                            << 32);
    ptp_master_set_frequency(s, now);

    held_frames_init(&s->answers, s->tap);
    s->sync_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ptp_master_sync, s);
    s->announce_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ptp_master_announce,
                                     s);
    /* Not both at once, as no real one would */
    s->sync_due = now + NANOSECONDS_PER_SECOND;
    s->announce_due = s->sync_due - 10 * SCALE_MS;
    timer_mod(s->sync_timer, s->sync_due);
    timer_mod(s->announce_timer, s->announce_due);
}

static void ptp_master_unrealize(DeviceState *dev)
{
    PTPMasterState *s = PTP_MASTER(dev);

    timer_free(s->sync_timer);
    timer_free(s->announce_timer);
    held_frames_cleanup(&s->answers);
    net_tap_free(s->tap);
}

static void ptp_master_get_error(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    visit_type_int64(v, name, &PTP_MASTER(obj)->error_ppt, errp);
}

static void ptp_master_set_error(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    PTPMasterState *s = PTP_MASTER(obj);

    if (ptp_visit_error_ppt(v, name, &s->error_ppt, errp) &&
        DEVICE(obj)->realized) {
        ptp_master_set_frequency(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
}

static void ptp_master_set_step(Object *obj, Visitor *v, const char *name,
                                void *opaque, Error **errp)
{
    PTPMasterState *s = PTP_MASTER(obj);
    int64_t value;

    if (!visit_type_int64(v, name, &value, errp)) {
        return;
    }
    if (!DEVICE(obj)->realized) {
        error_setg(errp, "%s is for a running machine: see time and time-ns",
                   name);
        return;
    }
    ptp_clock_step(&s->clock,
                   ptp_master_change(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)),
                   value);
}

static char *ptp_master_get_time(Object *obj, Error **errp)
{
    PTPMasterState *s = PTP_MASTER(obj);
    int64_t now = MAX(s->set_at, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));

    return ptp_clock_describe(&s->clock, now);
}

static bool ptp_master_get_enabled(Object *obj, Error **errp)
{
    return PTP_MASTER(obj)->enabled;
}

static void ptp_master_set_enabled(Object *obj, bool value, Error **errp)
{
    PTP_MASTER(obj)->enabled = value;
}

static void ptp_master_init(Object *obj)
{
    PTPMasterState *s = PTP_MASTER(obj);

    s->enabled = true;
    object_property_add_uint64_ptr(obj, "sent-syncs", &s->sent_syncs,
                                   OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "answered", &s->answered,
                                   OBJ_PROP_FLAG_READ);
}

static const Property ptp_master_properties[] = {
    DEFINE_PROP_STRING("netdev", PTPMasterState, netdev),
    DEFINE_PROP_MACADDR("mac", PTPMasterState, mac),
    DEFINE_PROP_STRING("ip", PTPMasterState, ip_text),
    DEFINE_PROP_STRING("transport", PTPMasterState, transport),
    DEFINE_PROP_UINT16("vlan", PTPMasterState, vlan, 0),
    DEFINE_PROP_UINT8("domain", PTPMasterState, domain, 0),
    DEFINE_PROP_UINT8("priority1", PTPMasterState, priority1, 128),
    DEFINE_PROP_UINT8("priority2", PTPMasterState, priority2, 128),
    /* Synchronized to a primary reference, within 100 ns, which is GNSS */
    DEFINE_PROP_UINT8("clock-class", PTPMasterState, clock_class, 6),
    DEFINE_PROP_UINT8("clock-accuracy", PTPMasterState, clock_accuracy, 0x21),
    DEFINE_PROP_UINT8("time-source", PTPMasterState, time_source, 0x20),
    DEFINE_PROP_UINT8("minor-version", PTPMasterState, minor_version, 0),
    DEFINE_PROP_INT32("log-sync", PTPMasterState, log_sync, 0),
    DEFINE_PROP_INT32("log-announce", PTPMasterState, log_announce, 1),
    DEFINE_PROP_INT32("log-delay-req", PTPMasterState, log_delay_req, 0),
    DEFINE_PROP_BOOL("one-step", PTPMasterState, one_step, false),
    /* 2026-01-01T00:00:00 UTC */
    DEFINE_PROP_UINT64("time", PTPMasterState, time_sec, 1767225637),
    DEFINE_PROP_UINT32("time-ns", PTPMasterState, time_ns, 0),
    DEFINE_PROP_UINT32("wander-ppt", PTPMasterState, wander_ppt, 0),
    DEFINE_PROP_UINT64("seed", PTPMasterState, seed, 1),
};

static const VMStateDescription vmstate_ptp_master = {
    .name = TYPE_PTP_MASTER,
    .unmigratable = 1,
};

static void ptp_master_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "PTP grandmaster on the network of a guest";
    dc->realize = ptp_master_realize;
    dc->unrealize = ptp_master_unrealize;
    dc->vmsd = &vmstate_ptp_master;
    device_class_set_props(dc, ptp_master_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    object_class_property_add(klass, "error-ppt", "int", &int64_type_info,
                              ptp_master_get_error, ptp_master_set_error,
                              NULL, NULL);
    object_class_property_add(klass, "step-ns", "int", &int64_type_info,
                              NULL, ptp_master_set_step, NULL, NULL);
    object_class_property_add_bool(klass, "enabled", ptp_master_get_enabled,
                                   ptp_master_set_enabled);
    object_class_property_add_str(klass, "clock-time", ptp_master_get_time,
                                  NULL);
}

static const TypeInfo ptp_master_types[] = {
    {
        .name           = TYPE_PTP_MASTER,
        .parent         = TYPE_DEVICE,
        .instance_size  = sizeof(PTPMasterState),
        .instance_init  = ptp_master_init,
        .class_init     = ptp_master_class_init,
    },
};

DEFINE_TYPES(ptp_master_types)
