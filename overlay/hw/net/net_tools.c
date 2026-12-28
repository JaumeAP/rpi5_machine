/*
 * Instruments for a network: a PTP grandmaster, an impairment and a recorder
 * of PTP messages
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * They sit on the cable between a guest's network interface and the netdev
 * it is connected to, so they work the same with any of either. Each is added
 * with -device:
 *
 *  ptp-master,netdev=N           a grandmaster (IEEE 1588-2019, end-to-end),
 *                                with the errors its properties give its clock;
 *  net-impair,netdev=N           loses, repeats, reorders and delays frames;
 *  ptp-recorder,netdev=N,file=F  writes the PTP messages that pass to a file.
 *
 * All masters are at the end of the cable, and the rest between them and the
 * guest, the later on the command line the nearer to it. Times are of
 * QEMU_CLOCK_VIRTUAL, and are those a frame should pass at, not those QEMU
 * got to it: the guest's time stampers see them too (hw/core/timed_irq.h).
 */

#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "qapi/visitor.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/timed_irq.h"
#include "hw/misc/instruments.h"
#include "hw/net/ptp_model.h"
#include "migration/vmstate.h"
#include "net/checksum.h"
#include "net/eth.h"
#include "net/filter.h"
#include "net/net.h"
#include "system/system.h"

#define VLAN_TAG_LEN            4
#define MIN_FRAME_LEN           60

/*
 * Where an instrument touches the cable
 */

#define TYPE_NET_TAP "net-tap"
OBJECT_DECLARE_SIMPLE_TYPE(NetTap, NET_TAP)

struct NetTap {
    NetFilterState parent_obj;

    /* A frame that comes by; true to take it off the cable */
    bool (*frame)(void *opaque, const uint8_t *buf, size_t len,
                  bool from_guest, int64_t when);
    void *opaque;
};

static ssize_t net_tap_receive_iov(NetFilterState *nf, NetClientState *sender,
                                   unsigned flags, const struct iovec *iov,
                                   int iovcnt, NetPacketSent *sent_cb)
{
    NetTap *tap = NET_TAP(nf);
    size_t len = iov_size(iov, iovcnt);
    g_autofree uint8_t *copy = NULL;
    const uint8_t *buf = iov[0].iov_base;

    if (!tap->frame) {
        return 0;
    }
    if (iovcnt > 1) {
        copy = g_malloc(len);
        iov_to_buf(iov, iovcnt, 0, copy, len);
        buf = copy;
    }
    return tap->frame(tap->opaque, buf, len, sender != nf->netdev,
                      timed_irq_when()) ? len : 0;
}

static void net_tap_class_init(ObjectClass *klass, const void *data)
{
    NETFILTER_CLASS(klass)->receive_iov = net_tap_receive_iov;
}

/* @position: "head" is the netdev's end, and "tail" the guest's */
static NetTap *net_tap_new(DeviceState *dev, const char *netdev,
                           const char *position, void *frame, Error **errp)
{
    Object *obj;
    NetTap *tap;

    if (!netdev) {
        error_setg(errp, "a netdev is missing: the one the guest's network "
                   "interface is connected to");
        return NULL;
    }
    obj = object_new_with_props(TYPE_NET_TAP, OBJECT(dev), "tap", errp,
                                "netdev", netdev, "position", position, NULL);
    if (!obj) {
        return NULL;
    }
    /* The device, its parent, holds the one reference */
    tap = NET_TAP(obj);
    tap->frame = frame;
    tap->opaque = dev;
    return tap;
}

/* Put a frame on the cable, from here on */
static void net_tap_send(NetTap *tap, const uint8_t *buf, size_t len,
                         bool from_guest, int64_t when)
{
    NetFilterState *nf = NETFILTER(tap);
    struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };
    int64_t outer = timed_enter(when);

    qemu_netfilter_pass_to_next(from_guest ? nf->netdev->peer : nf->netdev,
                                QEMU_NET_PACKET_FLAG_NONE, &iov, 1, nf);
    timed_leave(outer);
}

/*
 * Frames that are to be put on the cable at some time
 */

typedef struct HeldFrame {
    QTAILQ_ENTRY(HeldFrame) next;
    int64_t due;
    bool from_guest;
    size_t len;
    uint8_t buf[];
} HeldFrame;

typedef struct HeldFrames {
    QTAILQ_HEAD(, HeldFrame) list;      /* by due time, then by age */
    unsigned num;
    QEMUTimer *timer;
    NetTap *tap;
} HeldFrames;

static void held_frames_run(void *opaque)
{
    HeldFrames *held = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    HeldFrame *f;

    while ((f = QTAILQ_FIRST(&held->list)) && f->due <= now) {
        QTAILQ_REMOVE(&held->list, f, next);
        held->num--;
        net_tap_send(held->tap, f->buf, f->len, f->from_guest, f->due);
        g_free(f);
    }
    if (f) {
        timer_mod(held->timer, f->due);
    }
}

static void held_frames_add(HeldFrames *held, const uint8_t *buf, size_t len,
                            bool from_guest, int64_t due)
{
    HeldFrame *f = g_malloc(sizeof(*f) + len);
    HeldFrame *before = QTAILQ_LAST(&held->list);

    f->due = due;
    f->from_guest = from_guest;
    f->len = len;
    memcpy(f->buf, buf, len);
    held->num++;

    while (before && before->due > due) {
        before = QTAILQ_PREV(before, next);
    }
    if (before) {
        QTAILQ_INSERT_AFTER(&held->list, before, f, next);
    } else {
        QTAILQ_INSERT_HEAD(&held->list, f, next);
        timer_mod(held->timer, due);
    }
}

static void held_frames_init(HeldFrames *held, NetTap *tap)
{
    QTAILQ_INIT(&held->list);
    held->tap = tap;
    held->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, held_frames_run, held);
}

static void held_frames_cleanup(HeldFrames *held)
{
    HeldFrame *f, *next;

    timer_free(held->timer);
    QTAILQ_FOREACH_SAFE(f, &held->list, next, next) {
        g_free(f);
    }
}

/*
 * The messages of IEEE 1588-2019, clause 13
 */

enum {
    PTP_MSG_FOLLOW_UP = 8,
    PTP_MSG_DELAY_RESP = 9,
    PTP_MSG_PDELAY_RESP_FOLLOW_UP = 10,
    PTP_MSG_ANNOUNCE = 11,
    PTP_MSG_SIGNALING = 12,
    PTP_MSG_MANAGEMENT = 13,
};

#define PTP_HDR_LENGTH          2
#define PTP_HDR_DOMAIN          4
#define PTP_HDR_FLAGS           6
#define PTP_HDR_SOURCE          20      /* sourcePortIdentity */
#define PTP_HDR_CONTROL         32
#define PTP_HDR_LOG_INTERVAL    33
#define PTP_PORT_IDENTITY_LEN   10
#define PTP_BODY                PTP_HDR_LEN
#define PTP_EVENT_LEN           (PTP_BODY + PTP_TIMESTAMP_LEN)
#define PTP_DELAY_RESP_LEN      (PTP_EVENT_LEN + PTP_PORT_IDENTITY_LEN)
#define PTP_ANNOUNCE_LEN        64

/* The two octets of flagField */
#define PTP_FLAG_TWO_STEP       0x0200
#define PTP_FLAGS_TIME          0x003c  /* PTP timescale, traceable, UTC known */

#define UDP4_HDRS               (sizeof(struct eth_header) + 20 + 8)
#define MAX_PTP_FRAME           (UDP4_HDRS + VLAN_TAG_LEN + PTP_ANNOUNCE_LEN)

/* The clockIdentity of a MAC address, and port number 1 */
static void ptp_port_identity(uint8_t *id, const MACAddr *mac)
{
    memcpy(id, mac->a, 3);
    id[3] = 0xff;
    id[4] = 0xfe;
    memcpy(id + 5, mac->a + 3, 3);
    stw_be_p(id + 8, 1);
}

static uint8_t ptp_control_field(uint8_t type)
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

static size_t vlan_tag(uint8_t *frame, size_t len, unsigned vlan)
{
    memmove(frame + 12 + VLAN_TAG_LEN, frame + 12, len - 12);
    stw_be_p(frame + 12, ETH_P_VLAN);
    stw_be_p(frame + 14, vlan);
    return len + VLAN_TAG_LEN;
}

/*
 * A frame that passes, without its tag, if it may be a PTP message; others
 * are left alone, large as they may be. *@vlan is -1 for no tag.
 */
static bool ptp_frame_look(uint8_t *copy, size_t size, const uint8_t *buf,
                           size_t *len, PTPFrame *ptp, int *vlan)
{
    int64_t unused;

    *len = MIN(*len, size);
    memcpy(copy, buf, *len);
    *len = ptp_wire_open(copy, *len, &unused);
    *vlan = vlan_untag(copy, len);
    return ptp_frame_parse(copy, *len, ptp);
}

/*
 * The grandmaster
 */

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
    ptp_port_identity(ptp + PTP_HDR_SOURCE, &s->mac);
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
    stw_be_p(ptp + 44, 37);                     /* currentUtcOffset */
    ptp[47] = s->priority1;
    ptp[48] = s->clock_class;
    ptp[49] = s->clock_accuracy;
    stw_be_p(ptp + 50, 0x4e5d);                 /* offsetScaledLogVariance */
    ptp[52] = s->priority2;
    memcpy(ptp + 53, ptp + PTP_HDR_SOURCE, 8);  /* grandmasterIdentity */
    ptp[63] = s->time_source;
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
    s->tap = net_tap_new(dev, s->netdev, "head", ptp_master_frame, errp);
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
    object_unparent(OBJECT(s->tap));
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
    int64_t value;

    if (!visit_type_int64(v, name, &value, errp)) {
        return;
    }
    if (value < -PTP_CLOCK_MAX_ERROR_PPT || value > PTP_CLOCK_MAX_ERROR_PPT) {
        error_setg(errp, "%s is up to 10^9, 1000 ppm", name);
        return;
    }
    s->error_ppt = value;
    if (DEVICE(obj)->realized) {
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
    PTPTime time = ptp_clock_get(&s->clock, now);

    return g_strdup_printf("%" PRId64 " %" PRIu64 ".%09" PRIu32, now, time.sec,
                           time.ns);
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

/*
 * The impairment
 */

#define TYPE_NET_IMPAIR "net-impair"
OBJECT_DECLARE_SIMPLE_TYPE(NetImpairState, NET_IMPAIR)

/*
 * Of a million frames that go in "direction" ("to-guest", "from-guest" or
 * "both"), about "loss-ppm" are lost, "duplicate-ppm" come twice and
 * "reorder-ppm" stay behind for "reorder-delay" ns, so that later ones
 * overtake them. All are "delay" ns under way, and some more or less, of
 * standard deviation "jitter", but stay in order. No more than "limit" are on
 * their way at once. All but the direction may change while the machine runs.
 */
struct NetImpairState {
    DeviceState parent_obj;

    char *netdev;
    char *direction;
    uint32_t loss_ppm;
    uint32_t duplicate_ppm;
    uint32_t reorder_ppm;
    uint64_t reorder_delay;
    uint64_t delay;
    uint64_t jitter;
    uint32_t limit;
    uint64_t seed;

    bool acts[2];               /* on what goes to the guest, and comes */
    NetTap *tap;
    HeldFrames held;
    int64_t latest[2];          /* when the last in each direction arrives */
    Noise noise;
    uint64_t passed;
    uint64_t lost;
    uint64_t overrun;
    uint64_t duplicated;
    uint64_t reordered;
};

/* Longer than anyone's network, and far from an overflow */
#define NET_IMPAIR_MAX_DELAY    (100 * NANOSECONDS_PER_SECOND)

static bool net_impair_frame(void *opaque, const uint8_t *buf, size_t len,
                             bool from_guest, int64_t when)
{
    NetImpairState *s = opaque;
    int64_t *latest = &s->latest[from_guest];
    /* Each frame takes the same numbers, whatever becomes of it */
    bool lost = noise_happens(&s->noise, s->loss_ppm);
    bool duplicate = noise_happens(&s->noise, s->duplicate_ppm);
    bool reorder = noise_happens(&s->noise, s->reorder_ppm);
    double off = noise_normal(&s->noise) * MIN(s->jitter, NET_IMPAIR_MAX_DELAY);
    int64_t due = when + MIN(s->delay, NET_IMPAIR_MAX_DELAY) + llrint(off);

    if (!s->acts[from_guest]) {
        return false;
    }
    if (lost) {
        s->lost++;
        return true;
    }
    if (s->held.num >= s->limit) {
        s->overrun++;
        return true;
    }

    due = MAX(due, when);
    s->passed++;
    if (reorder) {
        s->reordered++;
        due = MAX(due, *latest) + MIN(s->reorder_delay, NET_IMPAIR_MAX_DELAY);
    } else {
        due = *latest = MAX(due, *latest);
    }
    held_frames_add(&s->held, buf, len, from_guest, due);
    if (duplicate) {
        s->duplicated++;
        held_frames_add(&s->held, buf, len, from_guest, due);
    }
    return true;
}

static void net_impair_realize(DeviceState *dev, Error **errp)
{
    NetImpairState *s = NET_IMPAIR(dev);
    const char *direction = s->direction ?: "both";

    s->acts[0] = !g_str_equal(direction, "from-guest");
    s->acts[1] = !g_str_equal(direction, "to-guest");
    if (s->acts[0] && s->acts[1] && !g_str_equal(direction, "both")) {
        error_setg(errp, "a direction is to-guest, from-guest or both, "
                   "not '%s'", direction);
        return;
    }
    s->tap = net_tap_new(dev, s->netdev, "tail", net_impair_frame, errp);
    if (!s->tap) {
        return;
    }
    s->noise = s->seed;
    held_frames_init(&s->held, s->tap);
}

static void net_impair_unrealize(DeviceState *dev)
{
    NetImpairState *s = NET_IMPAIR(dev);

    held_frames_cleanup(&s->held);
    object_unparent(OBJECT(s->tap));
}

static void net_impair_init(Object *obj)
{
    NetImpairState *s = NET_IMPAIR(obj);

    s->reorder_delay = SCALE_MS;
    s->limit = 10000;
    object_property_add_uint32_ptr(obj, "loss-ppm", &s->loss_ppm,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint32_ptr(obj, "duplicate-ppm", &s->duplicate_ppm,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint32_ptr(obj, "reorder-ppm", &s->reorder_ppm,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint64_ptr(obj, "reorder-delay", &s->reorder_delay,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint64_ptr(obj, "delay", &s->delay,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint64_ptr(obj, "jitter", &s->jitter,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint32_ptr(obj, "limit", &s->limit,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint64_ptr(obj, "passed", &s->passed,
                                   OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "lost", &s->lost, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "overrun", &s->overrun,
                                   OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "duplicated", &s->duplicated,
                                   OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "reordered", &s->reordered,
                                   OBJ_PROP_FLAG_READ);
}

static const Property net_impair_properties[] = {
    DEFINE_PROP_STRING("netdev", NetImpairState, netdev),
    DEFINE_PROP_STRING("direction", NetImpairState, direction),
    DEFINE_PROP_UINT64("seed", NetImpairState, seed, 1),
};

static const VMStateDescription vmstate_net_impair = {
    .name = TYPE_NET_IMPAIR,
    .unmigratable = 1,
};

static void net_impair_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Loss, duplication, reordering and delay on a guest's network";
    dc->realize = net_impair_realize;
    dc->unrealize = net_impair_unrealize;
    dc->vmsd = &vmstate_net_impair;
    device_class_set_props(dc, net_impair_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

/*
 * The recorder of PTP messages
 */

#define TYPE_PTP_RECORDER "ptp-recorder"
OBJECT_DECLARE_SIMPLE_TYPE(PTPRecorderState, PTP_RECORDER)

#define PTP_RECORDER_FLUSH_MS   100

/*
 * A line for each message: the time it passed in nanoseconds, "to-guest" or
 * "from-guest", its type, domain, the sourcePortIdentity, the sequenceId, the
 * correctionField in nanoseconds and the timestamp in it; then, for an
 * Announce, who is grandmaster and how good; and the VLAN if it has a tag.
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
    FILE *file;
    uint16_t sequence;
    QEMUTimer *flush;
    Notifier exit;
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
                               ldq_be_p(ptp + 53), ptp[47], ptp[48], ptp[52],
                               lduw_be_p(ptp + 61));
    }
    if (vlan >= 0) {
        g_string_append_printf(line, " vlan=%d", vlan);
    }

    if (fprintf(s->file, "%s\n", line->str) < 0) {
        error_report_once("ptp-recorder: cannot write to %s: %s", s->file_name,
                          strerror(errno));
    }
    /* What a killed QEMU leaves lacks at most this */
    if (!timer_pending(s->flush)) {
        timer_mod(s->flush, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
                            PTP_RECORDER_FLUSH_MS);
    }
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
    ptp_port_identity(ptp + PTP_HDR_SOURCE, &s->mac);
    stw_be_p(ptp + PTP_HDR_SEQUENCE_ID, s->sequence++);
    ptp[PTP_HDR_CONTROL] = ptp_control_field(PTP_MSG_DELAY_REQ);
    ptp[PTP_HDR_LOG_INTERVAL] = 0x7f;
    memset(ptp + PTP_BODY, 0, PTP_TIMESTAMP_LEN);
    net_checksum_calculate(frame, len, CSUM_ALL);

    when += PTP_MASTER_TURNAROUND_NS;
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

static void ptp_recorder_flush(void *opaque)
{
    fflush(PTP_RECORDER(opaque)->file);
}

static void ptp_recorder_exit(Notifier *notifier, void *data)
{
    fflush(container_of(notifier, PTPRecorderState, exit)->file);
}

static void ptp_recorder_realize(DeviceState *dev, Error **errp)
{
    PTPRecorderState *s = PTP_RECORDER(dev);
    MACAddr unset = { };

    if (!memcmp(&s->mac, &unset, sizeof(unset))) {
        s->mac = (MACAddr) { .a = { 0x02, 0x00, 0x00, 0x15, 0x88, 0x02 } };
    }
    if (!s->file_name) {
        error_setg(errp, "a ptp-recorder needs a file");
        return;
    }
    s->file = fopen(s->file_name, "w");
    if (!s->file) {
        error_setg_file_open(errp, errno, s->file_name);
        return;
    }
    s->tap = net_tap_new(dev, s->netdev, "tail", ptp_recorder_frame, errp);
    if (!s->tap) {
        fclose(s->file);
        return;
    }
    instrument_check_time(TYPE_PTP_RECORDER);
    held_frames_init(&s->requests, s->tap);
    s->flush = timer_new_ms(QEMU_CLOCK_REALTIME, ptp_recorder_flush, s);
    s->exit.notify = ptp_recorder_exit;
    qemu_add_exit_notifier(&s->exit);
}

static void ptp_recorder_unrealize(DeviceState *dev)
{
    PTPRecorderState *s = PTP_RECORDER(dev);

    qemu_remove_exit_notifier(&s->exit);
    held_frames_cleanup(&s->requests);
    object_unparent(OBJECT(s->tap));
    timer_free(s->flush);
    fclose(s->file);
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
}

static const TypeInfo net_tools_types[] = {
    {
        .name           = TYPE_NET_TAP,
        .parent         = TYPE_NETFILTER,
        .instance_size  = sizeof(NetTap),
        .class_init     = net_tap_class_init,
    },
    {
        .name           = TYPE_PTP_MASTER,
        .parent         = TYPE_DEVICE,
        .instance_size  = sizeof(PTPMasterState),
        .instance_init  = ptp_master_init,
        .class_init     = ptp_master_class_init,
    },
    {
        .name           = TYPE_NET_IMPAIR,
        .parent         = TYPE_DEVICE,
        .instance_size  = sizeof(NetImpairState),
        .instance_init  = net_impair_init,
        .class_init     = net_impair_class_init,
    },
    {
        .name           = TYPE_PTP_RECORDER,
        .parent         = TYPE_DEVICE,
        .instance_size  = sizeof(PTPRecorderState),
        .class_init     = ptp_recorder_class_init,
    },
};

DEFINE_TYPES(net_tools_types)
