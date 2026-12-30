/*
 * Where an instrument touches a guest's network cable
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/iov.h"
#include "qapi/error.h"
#include "hw/core/timed_irq.h"
#include "hw/net/net_tap.h"
#include "net/filter.h"
#include "net/net.h"

#define TYPE_NET_TAP "net-tap"
OBJECT_DECLARE_SIMPLE_TYPE(NetTap, NET_TAP)

struct NetTap {
    NetFilterState parent_obj;

    NetTapFrameFn *frame;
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

NetTap *net_tap_new(DeviceState *dev, const char *netdev, NetTapPlace place,
                    NetTapFrameFn *frame, Error **errp)
{
    Object *obj;
    NetTap *tap;

    if (!netdev) {
        error_setg(errp, "a netdev is missing: the one the guest's network "
                   "interface is connected to");
        return NULL;
    }
    /* The filters' "head" is the netdev's end, and "tail" the guest's */
    obj = object_new_with_props(TYPE_NET_TAP, OBJECT(dev), "tap", errp,
                                "netdev", netdev, "position",
                                place == NET_TAP_NEAR_GUEST ? "tail" : "head",
                                NULL);
    if (!obj) {
        return NULL;
    }
    /* The device, its parent, holds the one reference */
    tap = NET_TAP(obj);
    tap->frame = frame;
    tap->opaque = dev;
    return tap;
}

void net_tap_free(NetTap *tap)
{
    object_unparent(OBJECT(tap));
}

void net_tap_send(NetTap *tap, const uint8_t *buf, size_t len, bool from_guest,
                  int64_t when)
{
    NetFilterState *nf = NETFILTER(tap);
    struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };
    int64_t outer = timed_enter(when);

    qemu_netfilter_pass_to_next(from_guest ? nf->netdev->peer : nf->netdev,
                                QEMU_NET_PACKET_FLAG_NONE, &iov, 1, nf);
    timed_leave(outer);
}

struct HeldFrame {
    QTAILQ_ENTRY(HeldFrame) next;
    int64_t due;
    bool from_guest;
    size_t len;
    uint8_t buf[];
};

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

void held_frames_add(HeldFrames *held, const uint8_t *buf, size_t len,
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

void held_frames_init(HeldFrames *held, NetTap *tap)
{
    QTAILQ_INIT(&held->list);
    held->tap = tap;
    held->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, held_frames_run, held);
}

void held_frames_cleanup(HeldFrames *held)
{
    HeldFrame *f, *next;

    timer_free(held->timer);
    QTAILQ_FOREACH_SAFE(f, &held->list, next, next) {
        g_free(f);
    }
}

static const TypeInfo net_tap_types[] = {
    {
        .name           = TYPE_NET_TAP,
        .parent         = TYPE_NETFILTER,
        .instance_size  = sizeof(NetTap),
        .class_init     = net_tap_class_init,
    },
};

DEFINE_TYPES(net_tap_types)
