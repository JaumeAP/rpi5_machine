/*
 * An impairment for a guest's network
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 *  net-impair,netdev=N         loses, repeats, reorders and delays frames.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/instruments.h"
#include "hw/net/net_tap.h"
#include "migration/vmstate.h"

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
    s->tap = net_tap_new(dev, s->netdev, NET_TAP_NEAR_GUEST, net_impair_frame,
                         errp);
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
    net_tap_free(s->tap);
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

static const TypeInfo net_impair_types[] = {
    {
        .name           = TYPE_NET_IMPAIR,
        .parent         = TYPE_DEVICE,
        .instance_size  = sizeof(NetImpairState),
        .instance_init  = net_impair_init,
        .class_init     = net_impair_class_init,
    },
};

DEFINE_TYPES(net_impair_types)
