/*
 * Raspberry Pi RP1 SD/eMMC host controller
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A Synopsys DesignWare MSHC 1.70a, which QEMU's SDHCI stands in for, and
 * a configuration block with the generator of its card clock. The clock
 * runs at any rate: the generator keeps its settings, and reports that its
 * outputs run and at what division, which Linux reads back.
 *
 * Sources: the RP1 peripherals datasheet (build 2023-11-07), chapter 4, for
 * the host's features; drivers/mmc/host/sdhci-of-dwcmshc.c and
 * drivers/clk/clk-rp1-sdio.c in raspberrypi/linux rpi-6.18.y for the rest,
 * the generator's registers among it, which start at offset 4 of the block.
 * Unverified (PLAN.md P36): the host's capabilities, where the datasheet
 * does not give them, and how the generator divides.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/registerfields.h"
#include "hw/misc/rp1_atomic.h"
#include "hw/sd/rp1_sdio.h"
#include "migration/vmstate.h"
#include "trace.h"

/*
 * SDMA, ADMA2 with 64-bit addresses, high speed, 3.3 V and 1.8 V, and
 * 50 MHz clocks. DDR50 is the fastest mode the datasheet supports; the
 * device tree masks SDR50 and SDR104 out of SDIO1's capabilities, so the
 * host reports them. QEMU's SDHCI knows version 3 of the specification, not
 * the silicon's 4.20, so there is no ADMA3; version 4's addressing, which
 * Linux turns on, works.
 */
#define RP1_SDIO_CAPAREG        0x00000007156832b2ULL

REG32(CFG_MODE,         0x04)
    FIELD(CFG_MODE, SRC_SEL, 16, 2)
    FIELD(CFG_MODE, STEPS_PER_CYCLE, 28, 3)
REG32(CFG_FROMIP,       0x08)
REG32(CFG_LOCAL,        0x0c)
    FIELD(CFG_LOCAL, FREQ_SEL, 0, 10)
    FIELD(CFG_LOCAL, CLK2CARD_ON, 18, 1)
REG32(CFG_USE_LOCAL,    0x10)
    FIELD(CFG_USE_LOCAL, CLK2CARD_ON, 18, 1)
REG32(CFG_SD_DELAY,     0x14)
REG32(CFG_RX_DELAY,     0x18)
    FIELD(CFG_RX_DELAY, FIXED, 0, 5)
    FIELD(CFG_RX_DELAY, ACTUAL, 20, 5)
REG32(CFG_NDIV,         0x1c)
    FIELD(CFG_NDIV, DIVA, 16, 4)
    FIELD(CFG_NDIV, DIVB, 20, 9)
REG32(CFG_CS,           0x20)
    FIELD(CFG_CS, RESET, 0, 1)
    FIELD(CFG_CS, TX_CLK_RUNNING, 8, 1)
    FIELD(CFG_CS, SD_CLK_RUNNING, 12, 1)
    FIELD(CFG_CS, RX_CLK_RUNNING, 16, 1)

/* The host's SD clock enable */
#define CLKCON_SDCLK_EN         BIT(2)

/* The bits software can write, by register */
static const uint32_t rp1_sdio_cfg_wmask[RP1_SDIO_CFG_NUM_REGS] = {
    [R_CFG_MODE] = R_CFG_MODE_SRC_SEL_MASK | R_CFG_MODE_STEPS_PER_CYCLE_MASK,
    [R_CFG_LOCAL] = 0x1f9713ff,
    [R_CFG_USE_LOCAL] = 0x01951001,
    [R_CFG_SD_DELAY] = 0x1f,
    [R_CFG_RX_DELAY] = 0x1003331f,
    [R_CFG_CS] = R_CFG_CS_RESET_MASK,
};

static bool rp1_sdio_card_clock_on(RP1SDIOState *s)
{
    if (FIELD_EX32(s->cfg[R_CFG_USE_LOCAL], CFG_USE_LOCAL, CLK2CARD_ON)) {
        return FIELD_EX32(s->cfg[R_CFG_LOCAL], CFG_LOCAL, CLK2CARD_ON);
    }
    return s->sdhci.clkcon & CLKCON_SDCLK_EN;
}

/* The division FREQ_SEL asks for, as the product of two dividers */
static uint32_t rp1_sdio_ndiv(RP1SDIOState *s)
{
    uint32_t div = FIELD_EX32(s->cfg[R_CFG_LOCAL], CFG_LOCAL, FREQ_SEL) + 1;
    uint32_t diva = div >> R_CFG_NDIV_DIVB_LENGTH ? 4 : 1;

    return diva << R_CFG_NDIV_DIVA_SHIFT |
           (div / diva) << R_CFG_NDIV_DIVB_SHIFT;
}

static uint32_t rp1_sdio_cs(RP1SDIOState *s)
{
    uint32_t value = s->cfg[R_CFG_CS];
    bool run = !FIELD_EX32(value, CFG_CS, RESET) &&
               FIELD_EX32(s->cfg[R_CFG_MODE], CFG_MODE, SRC_SEL);

    value = FIELD_DP32(value, CFG_CS, TX_CLK_RUNNING, run);
    value = FIELD_DP32(value, CFG_CS, RX_CLK_RUNNING, run);
    return FIELD_DP32(value, CFG_CS, SD_CLK_RUNNING,
                      run && rp1_sdio_card_clock_on(s));
}

static uint64_t rp1_sdio_cfg_read(void *opaque, hwaddr offset, unsigned size)
{
    RP1SDIOState *s = RP1_SDIO(opaque);
    hwaddr reg = rp1_atomic_reg(offset);
    uint32_t value = 0;

    switch (reg) {
    case A_CFG_MODE:
    case A_CFG_LOCAL:
    case A_CFG_USE_LOCAL:
    case A_CFG_SD_DELAY:
        value = s->cfg[reg / 4];
        break;
    case A_CFG_RX_DELAY:
        value = s->cfg[R_CFG_RX_DELAY];
        value = FIELD_DP32(value, CFG_RX_DELAY, ACTUAL,
                           FIELD_EX32(value, CFG_RX_DELAY, FIXED));
        break;
    case A_CFG_NDIV:
        value = rp1_sdio_ndiv(s);
        break;
    case A_CFG_CS:
        value = rp1_sdio_cs(s);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unmodelled register 0x%04" HWADDR_PRIx
                      "\n", __func__, offset);
        break;
    }

    trace_rp1_sdio_cfg_read(DEVICE(s)->canonical_path, offset, value);
    return value;
}

static void rp1_sdio_cfg_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    RP1SDIOState *s = RP1_SDIO(opaque);
    hwaddr reg = rp1_atomic_reg(offset);

    trace_rp1_sdio_cfg_write(DEVICE(s)->canonical_path, offset, value);
    if (reg / 4 >= RP1_SDIO_CFG_NUM_REGS || !rp1_sdio_cfg_wmask[reg / 4]) {
        qemu_log_mask(LOG_UNIMP, "%s: unmodelled or read-only register 0x%04"
                      HWADDR_PRIx "\n", __func__, offset);
        return;
    }
    s->cfg[reg / 4] = rp1_atomic_apply(rp1_atomic_op(offset),
                                       s->cfg[reg / 4], value) &
                      rp1_sdio_cfg_wmask[reg / 4];
}

static const MemoryRegionOps rp1_sdio_cfg_ops = {
    .read = rp1_sdio_cfg_read,
    .write = rp1_sdio_cfg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void rp1_sdio_reset_hold(Object *obj, ResetType type)
{
    RP1SDIOState *s = RP1_SDIO(obj);

    memset(s->cfg, 0, sizeof(s->cfg));
    s->cfg[R_CFG_CS] = R_CFG_CS_RESET_MASK;
}

static void rp1_sdio_init(Object *obj)
{
    RP1SDIOState *s = RP1_SDIO(obj);
    DeviceState *sdhci;

    object_initialize_child(obj, "sdhci", &s->sdhci, TYPE_SYSBUS_SDHCI);
    sdhci = DEVICE(&s->sdhci);
    qdev_prop_set_uint8(sdhci, "sd-spec-version", 3);
    qdev_prop_set_uint8(sdhci, "uhs", UHS_I);
    qdev_prop_set_uint64(sdhci, "capareg", RP1_SDIO_CAPAREG);
    memory_region_init_io(&s->cfg_iomem, obj, &rp1_sdio_cfg_ops, s,
                          "rp1.sdio-cfg", RP1_SDIO_CFG_SIZE);
}

static void rp1_sdio_realize(DeviceState *dev, Error **errp)
{
    RP1SDIOState *s = RP1_SDIO(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    SysBusDevice *sdhci = SYS_BUS_DEVICE(&s->sdhci);

    if (!sysbus_realize(sdhci, errp)) {
        return;
    }
    if (s->bus_name) {
        /* Every SDHCI calls its bus "sd-bus": tell this one apart */
        BusState *bus = BUS(&s->sdhci.sdbus);

        g_free(bus->name);
        bus->name = g_strdup(s->bus_name);
    }
    sysbus_init_mmio(sbd, sysbus_mmio_get_region(sdhci, 0));
    sysbus_init_mmio(sbd, &s->cfg_iomem);
    sysbus_pass_irq(sbd, sdhci);
}

static const VMStateDescription vmstate_rp1_sdio = {
    .name = TYPE_RP1_SDIO,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(cfg, RP1SDIOState, RP1_SDIO_CFG_NUM_REGS),
        VMSTATE_END_OF_LIST()
    }
};

static const Property rp1_sdio_properties[] = {
    DEFINE_PROP_STRING("bus-name", RP1SDIOState, bus_name),
};

static void rp1_sdio_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = rp1_sdio_reset_hold;
    dc->realize = rp1_sdio_realize;
    dc->vmsd = &vmstate_rp1_sdio;
    dc->desc = "Raspberry Pi RP1 SD/eMMC host controller";
    device_class_set_props(dc, rp1_sdio_properties);
}

static const TypeInfo rp1_sdio_types[] = {
    {
        .name           = TYPE_RP1_SDIO,
        .parent         = TYPE_SYS_BUS_DEVICE,
        .instance_size  = sizeof(RP1SDIOState),
        .instance_init  = rp1_sdio_init,
        .class_init     = rp1_sdio_class_init,
    },
};

DEFINE_TYPES(rp1_sdio_types)
