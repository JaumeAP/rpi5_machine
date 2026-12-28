/*
 * Where an instrument touches a guest's network cable
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The cable is between a guest's network interface and the netdev it is
 * connected to, so the instruments work the same with any of either. Frames
 * have the time they pass at, of QEMU_CLOCK_VIRTUAL, which is the one they
 * should, not that at which QEMU got to them: the guest's time stampers see
 * it too (hw/core/timed_irq.h).
 */

#ifndef HW_NET_NET_TAP_H
#define HW_NET_NET_TAP_H

#include "hw/core/qdev.h"
#include "qemu/queue.h"
#include "qemu/timer.h"

typedef struct NetTap NetTap;

/* A frame that comes by; true to take it off the cable */
typedef bool NetTapFrameFn(void *opaque, const uint8_t *buf, size_t len,
                           bool from_guest, int64_t when);

typedef enum NetTapPlace {
    NET_TAP_FAR_END,            /* the netdev's */
    NET_TAP_NEAR_GUEST,         /* the last to come is the nearest */
} NetTapPlace;

/* @dev is what @frame gets as opaque, and owns the tap */
NetTap *net_tap_new(DeviceState *dev, const char *netdev, NetTapPlace place,
                    NetTapFrameFn *frame, Error **errp);
void net_tap_free(NetTap *tap);

/* Put a frame on the cable, from here on */
void net_tap_send(NetTap *tap, const uint8_t *buf, size_t len, bool from_guest,
                  int64_t when);

/* Frames that are to be put on the cable at some time */
typedef struct HeldFrame HeldFrame;

typedef struct HeldFrames {
    QTAILQ_HEAD(, HeldFrame) list;      /* by due time, then by age */
    unsigned num;
    QEMUTimer *timer;
    NetTap *tap;
} HeldFrames;

void held_frames_init(HeldFrames *held, NetTap *tap);
void held_frames_cleanup(HeldFrames *held);
void held_frames_add(HeldFrames *held, const uint8_t *buf, size_t len,
                     bool from_guest, int64_t due);

#endif /* HW_NET_NET_TAP_H */
