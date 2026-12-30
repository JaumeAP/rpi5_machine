/*
 * Ethernet PHY behind a Cadence GEM
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The GEM model has a PHY of its own with the registers IEEE 802.3 defines.
 * A device of this abstract type, set as the GEM's "phy", adds to it what a
 * given part has: the registers from 16 on, and what the part does to the
 * frames that pass through it.
 */

#ifndef HW_NET_GEM_PHY_H
#define HW_NET_GEM_PHY_H

#include "hw/core/qdev.h"
#include "qom/object.h"

#define TYPE_GEM_PHY "gem-phy"
OBJECT_DECLARE_TYPE(GemPhyState, GemPhyClass, GEM_PHY)

/* The first of the registers left to each vendor */
#define GEM_PHY_VENDOR_REG      16

struct GemPhyState {
    DeviceState parent_obj;
};

/*
 * All times are of QEMU_CLOCK_VIRTUAL: when the access or the frame got to
 * the PHY, which may be a little before the call. Any method may be NULL.
 */
struct GemPhyClass {
    DeviceClass parent_class;

    /* Registers GEM_PHY_VENDOR_REG to 31 */
    uint16_t (*read)(GemPhyState *phy, unsigned reg, int64_t when);
    void (*write)(GemPhyState *phy, unsigned reg, uint16_t value,
                  int64_t when);
    /* Software reset, by register 0 */
    void (*soft_reset)(GemPhyState *phy);
    void (*link)(GemPhyState *phy, bool up);
    /* A frame leaves; the PHY may change its bytes, not its length */
    void (*transmit)(GemPhyState *phy, uint8_t *buf, size_t len,
                     int64_t when);
    /*
     * A frame arrives. If the PHY changes it, the result goes to @out, with
     * room for @max bytes, and its length is returned; else 0.
     */
    size_t (*receive)(GemPhyState *phy, const uint8_t *buf, size_t len,
                      uint8_t *out, size_t max, int64_t when);
};

/*
 * What the MAC calls. @phy may be NULL, and then nothing happens; so it does
 * if the PHY has no such method. The first two say whether they did it.
 */
bool gem_phy_vendor_read(GemPhyState *phy, unsigned reg, int64_t when,
                         uint16_t *value);
bool gem_phy_vendor_write(GemPhyState *phy, unsigned reg, uint16_t value,
                          int64_t when);
void gem_phy_cold_reset(GemPhyState *phy);
void gem_phy_soft_reset(GemPhyState *phy);
void gem_phy_link(GemPhyState *phy, bool up);
void gem_phy_transmit(GemPhyState *phy, uint8_t *buf, size_t len, int64_t when);
size_t gem_phy_receive(GemPhyState *phy, const uint8_t *buf, size_t len,
                       uint8_t *out, size_t max, int64_t when);

#endif /* HW_NET_GEM_PHY_H */
