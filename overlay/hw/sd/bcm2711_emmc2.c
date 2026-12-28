/*
 * Broadcom BCM2711 EMMC2 SD host controller
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The Raspberry Pi 4's SD card slot is on this host, an Arasan SD Host
 * Controller 3.00. No public register description: as Linux
 * drivers/mmc/host/sdhci-iproc.c ("brcm,bcm2711-emmc2") uses it. It is
 * QEMU's SDHCI with two limits, which software written for other hosts
 * trips over:
 *
 * - its registers take accesses of 32 bits only. Others fault here, where
 *   what the silicon does with them is not known.
 * - it may lose a write to a register that follows another to the same
 *   register within two cycles of the card's clock. The model always
 *   loses it, and logs a guest error. Linux waits 10 us after every write
 *   while the clock is at 400 kHz or below, or stopped: a stopped clock
 *   counts as one of 400 kHz here. Clock Control loses nothing: to go from
 *   one fast clock to another, Linux writes it three times in a row, with
 *   the clock stopped and without a wait.
 *
 * The slot's supply and the level of its signals are the board's: neither
 * Power Control nor Host Control 2 reaches the card.
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/core/qdev-properties.h"
#include "hw/sd/bcm2711_emmc2.h"
#include "migration/vmstate.h"
#include "trace.h"

/*
 * The capabilities, from the log of a Raspberry Pi 4's Linux: SDMA and
 * ADMA2 with 32-bit addresses, high speed, 3.3 V and 1.8 V, a 100 MHz base
 * clock, and the UHS-I modes SDR50 (with tuning) and DDR50, but not SDR104.
 * Unverified (PLAN.md P38): the capabilities on hardware.
 */
#define BCM2711_EMMC2_CAPAREG   0x0000a52545ee6432ULL
#define BCM2711_EMMC2_BASE_HZ   (100 * 1000 * 1000)

/* What a stopped clock counts as: the fastest a card may be started with */
#define BCM2711_EMMC2_IDLE_HZ   (400 * 1000)

/* Clock Control, with Timeout Control and Software Reset above it */
#define CLOCK_CONTROL           0x2c
#define CLOCK_CARD_ENABLE       BIT(2)

/* How long two cycles of the card's clock take, in ns */
static int64_t bcm2711_emmc2_two_cycles(BCM2711EMMC2State *s)
{
    uint32_t clkcon = s->sdhci.clkcon;
    uint32_t divisor = extract32(clkcon, 8, 8) | extract32(clkcon, 6, 2) << 8;
    uint32_t hz = BCM2711_EMMC2_BASE_HZ / (divisor ? 2 * divisor : 1);

    if (!(clkcon & CLOCK_CARD_ENABLE)) {
        hz = BCM2711_EMMC2_IDLE_HZ;
    }
    return DIV_ROUND_UP(2 * NANOSECONDS_PER_SECOND, hz);
}

static MemTxResult bcm2711_emmc2_read(void *opaque, hwaddr offset,
                                      uint64_t *value, unsigned size,
                                      MemTxAttrs attrs)
{
    BCM2711EMMC2State *s = BCM2711_EMMC2(opaque);

    return memory_region_dispatch_read(&s->sdhci.iomem, offset, value,
                                       MO_32 | MO_LE, attrs);
}

static MemTxResult bcm2711_emmc2_write(void *opaque, hwaddr offset,
                                       uint64_t value, unsigned size,
                                       MemTxAttrs attrs)
{
    BCM2711EMMC2State *s = BCM2711_EMMC2(opaque);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    MemTxResult result;

    if (offset != CLOCK_CONTROL && now < s->busy_until[offset / 4]) {
        trace_bcm2711_emmc2_lost(offset, value);
        qemu_log_mask(LOG_GUEST_ERROR, "%s: write of 0x%08" PRIx64
                      " to 0x%02" HWADDR_PRIx " lost: within two cycles of "
                      "the card's clock of the one before\n", __func__,
                      value, offset);
        return MEMTX_OK;
    }
    result = memory_region_dispatch_write(&s->sdhci.iomem, offset, value,
                                          MO_32 | MO_LE, attrs);
    s->busy_until[offset / 4] = now + bcm2711_emmc2_two_cycles(s);
    return result;
}

static const MemoryRegionOps bcm2711_emmc2_ops = {
    .read_with_attrs = bcm2711_emmc2_read,
    .write_with_attrs = bcm2711_emmc2_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void bcm2711_emmc2_reset_enter(Object *obj, ResetType type)
{
    BCM2711EMMC2State *s = BCM2711_EMMC2(obj);

    memset(s->busy_until, 0, sizeof(s->busy_until));
}

static void bcm2711_emmc2_init(Object *obj)
{
    BCM2711EMMC2State *s = BCM2711_EMMC2(obj);
    DeviceState *sdhci;

    object_initialize_child(obj, "sdhci", &s->sdhci, TYPE_SYSBUS_SDHCI);
    sdhci = DEVICE(&s->sdhci);
    qdev_prop_set_uint8(sdhci, "sd-spec-version", 3);
    qdev_prop_set_uint8(sdhci, "uhs", UHS_I);
    qdev_prop_set_uint64(sdhci, "capareg", BCM2711_EMMC2_CAPAREG);
    qdev_prop_set_bit(sdhci, "external-supply", true);
    qdev_prop_set_bit(sdhci, "pending-insert-quirk", true);
}

static void bcm2711_emmc2_realize(DeviceState *dev, Error **errp)
{
    BCM2711EMMC2State *s = BCM2711_EMMC2(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    SysBusDevice *sdhci = SYS_BUS_DEVICE(&s->sdhci);

    if (!sysbus_realize(sdhci, errp)) {
        return;
    }
    memory_region_init_io(&s->iomem, OBJECT(s), &bcm2711_emmc2_ops, s,
                          TYPE_BCM2711_EMMC2, BCM2711_EMMC2_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_pass_irq(sbd, sdhci);
}

static const VMStateDescription vmstate_bcm2711_emmc2 = {
    .name = TYPE_BCM2711_EMMC2,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_INT64_ARRAY(busy_until, BCM2711EMMC2State,
                            BCM2711_EMMC2_SIZE / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void bcm2711_emmc2_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.enter = bcm2711_emmc2_reset_enter;
    dc->realize = bcm2711_emmc2_realize;
    dc->vmsd = &vmstate_bcm2711_emmc2;
    dc->desc = "Broadcom BCM2711 EMMC2 SD host controller";
    /* Reason: part of the BCM2711, mapped and wired up by its peripherals */
    dc->user_creatable = false;
}

static const TypeInfo bcm2711_emmc2_types[] = {
    {
        .name = TYPE_BCM2711_EMMC2,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(BCM2711EMMC2State),
        .instance_init = bcm2711_emmc2_init,
        .class_init = bcm2711_emmc2_class_init,
    },
};

DEFINE_TYPES(bcm2711_emmc2_types)
