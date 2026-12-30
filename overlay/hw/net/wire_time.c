/*
 * The time of the frames on a cable between two QEMUs
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 *  wire-time,netdev=N          on both machines, tells each when a frame left
 *                              the other.
 *
 * They share one host's clock but not one QEMU_CLOCK_VIRTUAL. What leaves
 * takes with it, after a mark, when that was by the host's clock; from what
 * arrives, that is taken off and turned into this machine's virtual time. A
 * frame without the mark passes at the time it has. This is at the far end of
 * the cable, so what a net-impair does to a frame's time counts.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qapi/error.h"
#include "exec/icount.h"
#include "hw/core/qdev-properties.h"
#include "hw/net/net_tap.h"
#include "migration/vmstate.h"
#include "net/eth.h"
#include "system/cpu-timers.h"

#define TYPE_WIRE_TIME "wire-time"
OBJECT_DECLARE_SIMPLE_TYPE(WireTimeState, WIRE_TIME)

struct WireTimeState {
    DeviceState parent_obj;

    char *netdev;

    NetTap *tap;
};

static const uint8_t wire_time_mark[8] = "\x1fwire\x15\x88\x02";

#define TRAILER_LEN             (sizeof(wire_time_mark) + 8)

static bool wire_time_frame(void *opaque, const uint8_t *buf, size_t len,
                            bool from_guest, int64_t when)
{
    WireTimeState *s = opaque;
    g_autofree uint8_t *marked = NULL;
    const uint8_t *trailer;

    if (from_guest) {
        marked = g_malloc(len + TRAILER_LEN);
        memcpy(marked, buf, len);
        memcpy(marked + len, wire_time_mark, sizeof(wire_time_mark));
        stq_be_p(marked + len + sizeof(wire_time_mark),
                 when - cpu_get_clock_offset());
        net_tap_send(s->tap, marked, len + TRAILER_LEN, true, when);
        return true;
    }

    if (len < sizeof(struct eth_header) + TRAILER_LEN) {
        return false;
    }
    trailer = buf + len - TRAILER_LEN;
    if (memcmp(trailer, wire_time_mark, sizeof(wire_time_mark))) {
        return false;
    }
    when = ldq_be_p(trailer + sizeof(wire_time_mark)) + cpu_get_clock_offset();
    net_tap_send(s->tap, buf, len - TRAILER_LEN, false, when);
    return true;
}

static void wire_time_realize(DeviceState *dev, Error **errp)
{
    WireTimeState *s = WIRE_TIME(dev);

    if (icount_enabled()) {
        error_setg(errp, "wire-time needs the host's clock, which -icount "
                   "does without");
        return;
    }
    s->tap = net_tap_new(dev, s->netdev, NET_TAP_FAR_END, wire_time_frame,
                         errp);
}

static void wire_time_unrealize(DeviceState *dev)
{
    net_tap_free(WIRE_TIME(dev)->tap);
}

static const Property wire_time_properties[] = {
    DEFINE_PROP_STRING("netdev", WireTimeState, netdev),
};

static const VMStateDescription vmstate_wire_time = {
    .name = TYPE_WIRE_TIME,
    .unmigratable = 1,
};

static void wire_time_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "The time of the frames on a cable between two QEMUs";
    dc->realize = wire_time_realize;
    dc->unrealize = wire_time_unrealize;
    dc->vmsd = &vmstate_wire_time;
    device_class_set_props(dc, wire_time_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo wire_time_types[] = {
    {
        .name           = TYPE_WIRE_TIME,
        .parent         = TYPE_DEVICE,
        .instance_size  = sizeof(WireTimeState),
        .class_init     = wire_time_class_init,
    },
};

DEFINE_TYPES(wire_time_types)
