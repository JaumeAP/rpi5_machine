/*
 * Ethernet PHY behind a Cadence GEM
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/net/gem_phy.h"

bool gem_phy_vendor_read(GemPhyState *phy, unsigned reg, int64_t when,
                         uint16_t *value)
{
    if (!phy || reg < GEM_PHY_VENDOR_REG || !GEM_PHY_GET_CLASS(phy)->read) {
        return false;
    }
    *value = GEM_PHY_GET_CLASS(phy)->read(phy, reg, when);
    return true;
}

bool gem_phy_vendor_write(GemPhyState *phy, unsigned reg, uint16_t value,
                          int64_t when)
{
    if (!phy || reg < GEM_PHY_VENDOR_REG || !GEM_PHY_GET_CLASS(phy)->write) {
        return false;
    }
    GEM_PHY_GET_CLASS(phy)->write(phy, reg, value, when);
    return true;
}

void gem_phy_cold_reset(GemPhyState *phy)
{
    if (phy) {
        device_cold_reset(DEVICE(phy));
    }
}

void gem_phy_soft_reset(GemPhyState *phy)
{
    if (phy && GEM_PHY_GET_CLASS(phy)->soft_reset) {
        GEM_PHY_GET_CLASS(phy)->soft_reset(phy);
    }
}

void gem_phy_link(GemPhyState *phy, bool up)
{
    if (phy && GEM_PHY_GET_CLASS(phy)->link) {
        GEM_PHY_GET_CLASS(phy)->link(phy, up);
    }
}

void gem_phy_transmit(GemPhyState *phy, uint8_t *buf, size_t len, int64_t when)
{
    if (phy && GEM_PHY_GET_CLASS(phy)->transmit) {
        GEM_PHY_GET_CLASS(phy)->transmit(phy, buf, len, when);
    }
}

size_t gem_phy_receive(GemPhyState *phy, const uint8_t *buf, size_t len,
                       uint8_t *out, size_t max, int64_t when)
{
    if (!phy || !GEM_PHY_GET_CLASS(phy)->receive) {
        return 0;
    }
    return GEM_PHY_GET_CLASS(phy)->receive(phy, buf, len, out, max, when);
}

static const TypeInfo gem_phy_types[] = {
    {
        .name           = TYPE_GEM_PHY,
        .parent         = TYPE_DEVICE,
        .instance_size  = sizeof(GemPhyState),
        .class_size     = sizeof(GemPhyClass),
        .abstract       = true,
    },
};

DEFINE_TYPES(gem_phy_types)
