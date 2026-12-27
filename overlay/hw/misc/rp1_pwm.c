/*
 * Raspberry Pi RP1 pulse-width modulator
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Four channels. The model keeps their settings, and gives the share of the
 * time each output is high as the properties "duty0" to "duty3"; it does not
 * run their counters. So the pins do not move, a channel's counter does not
 * raise its RELOAD interrupt, and a word written to the duty cycle FIFO is
 * taken at once, which leaves the FIFO always empty.
 *
 * Source: the RP1 peripherals datasheet (build 2023-11-07), section 3.4. On
 * a Raspberry Pi 5, channel 3 of PWM1 drives the fan. The RP1's own
 * firmware, which is not modelled, measures its speed, and leaves it in
 * that block's CHAN2_PHASE, where Linux's pwm-fan reads it: here it is 0.
 */

#include "qemu/osdep.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "qapi/visitor.h"
#include "hw/core/irq.h"
#include "hw/core/registerfields.h"
#include "hw/misc/rp1_atomic.h"
#include "hw/misc/rp1_pwm.h"
#include "migration/vmstate.h"
#include "trace.h"

REG32(GLOBAL_CTRL,      0x00)
    FIELD(GLOBAL_CTRL, CHAN_EN, 0, RP1_PWM_NUM_CHANNELS)
    FIELD(GLOBAL_CTRL, SET_UPDATE, 31, 1)
REG32(FIFO_CTRL,        0x04)
    FIELD(FIFO_CTRL, FLUSH, 5, 1)
    FIELD(FIFO_CTRL, FLUSH_DONE, 6, 1)
    FIELD(FIFO_CTRL, THRESHOLD, 11, 5)
    FIELD(FIFO_CTRL, DWELL_TIME, 16, 5)
    FIELD(FIFO_CTRL, DREQ_EN, 31, 1)
#define FIFO_CTRL_WMASK (R_FIFO_CTRL_FLUSH_MASK | \
                         R_FIFO_CTRL_THRESHOLD_MASK | \
                         R_FIFO_CTRL_DWELL_TIME_MASK | \
                         R_FIFO_CTRL_DREQ_EN_MASK)
REG32(COMMON_RANGE,     0x08)
REG32(COMMON_DUTY,      0x0c)
REG32(DUTY_FIFO,        0x10)
/* The first channel's registers, and the last one's last */
REG32(CHAN0_CTRL,       0x14)
    FIELD(CHAN_CTRL, MODE, 0, 3)
    FIELD(CHAN_CTRL, INVERT, 3, 1)
    FIELD(CHAN_CTRL, BIND, 4, 1)
    FIELD(CHAN_CTRL, USEFIFO, 5, 1)
    FIELD(CHAN_CTRL, FIFO_POP_MASK, 8, 1)
#define CHAN_CTRL_WMASK 0xfffff1ff
REG32(CHAN3_DUTY,       0x50)
REG32(INTR,             0x54)
REG32(INTE,             0x58)
REG32(INTF,             0x5c)
REG32(INTS,             0x60)
#define INT_FIFO_EMPTY  BIT(2)
#define INT_DREQ_ACTIVE BIT(4)
#define INT_RELOAD      MAKE_64BIT_MASK(5, RP1_PWM_NUM_CHANNELS)
#define INT_MASK        MAKE_64BIT_MASK(0, 9)

enum {
    CHAN_CTRL,
    CHAN_RANGE,
    CHAN_PHASE,
    CHAN_DUTY,
    CHAN_NUM_REGS,
};

enum {
    MODE_TRAILING_EDGE = 1,
    MODE_PHASE_CORRECT = 2,
    MODE_PULSE_DENSITY = 3,
    MODE_LEADING_EDGE = 6,
};

#define PPM             1000000

static unsigned rp1_pwm_chan_reg(unsigned n, unsigned reg)
{
    return R_CHAN0_CTRL + n * CHAN_NUM_REGS + reg;
}

/* An output's duty cycle; the serialisers and pulse position count as low */
static uint32_t rp1_pwm_duty(RP1PWMState *s, unsigned n)
{
    uint32_t ctrl = s->ctrl[n];
    uint32_t range = s->regs[rp1_pwm_chan_reg(n, CHAN_RANGE)];
    uint32_t duty = s->regs[rp1_pwm_chan_reg(n, CHAN_DUTY)];
    uint32_t ppm = 0;

    if (!extract32(s->enabled, n, 1)) {
        return 0;
    }
    if (FIELD_EX32(ctrl, CHAN_CTRL, BIND)) {
        range = s->common_range;
        duty = s->regs[FIELD_EX32(ctrl, CHAN_CTRL, USEFIFO) ? R_DUTY_FIFO :
                                                              R_COMMON_DUTY];
    }
    switch (FIELD_EX32(ctrl, CHAN_CTRL, MODE)) {
    case MODE_TRAILING_EDGE:
    case MODE_PHASE_CORRECT:
    case MODE_PULSE_DENSITY:
    case MODE_LEADING_EDGE:
        if (duty >= range) {
            ppm = duty ? PPM : 0;
        } else {
            ppm = muldiv64(duty, PPM, range);
        }
        break;
    }
    return FIELD_EX32(ctrl, CHAN_CTRL, INVERT) ? PPM - ppm : ppm;
}

/* The FIFO is empty, so its level is below any threshold */
static uint32_t rp1_pwm_ints(RP1PWMState *s)
{
    return ((INT_FIFO_EMPTY | INT_DREQ_ACTIVE) & s->regs[R_INTE]) |
           s->regs[R_INTF];
}

static void rp1_pwm_update_irq(RP1PWMState *s)
{
    qemu_set_irq(s->irq, !!rp1_pwm_ints(s));
}

static uint64_t rp1_pwm_read(void *opaque, hwaddr offset, unsigned size)
{
    RP1PWMState *s = RP1_PWM(opaque);
    hwaddr reg = rp1_atomic_reg(offset);
    uint32_t value = 0;

    switch (reg) {
    case A_FIFO_CTRL:
        value = FIELD_DP32(s->regs[R_FIFO_CTRL], FIFO_CTRL, FLUSH_DONE,
                           FIELD_EX32(s->regs[R_FIFO_CTRL], FIFO_CTRL, FLUSH));
        break;
    case A_DUTY_FIFO:
        /* Write-only */
        break;
    case A_INTR:
        value = INT_FIFO_EMPTY | INT_DREQ_ACTIVE;
        break;
    case A_INTS:
        value = rp1_pwm_ints(s);
        break;
    case A_GLOBAL_CTRL:
    case A_COMMON_RANGE:
    case A_COMMON_DUTY:
    case A_CHAN0_CTRL ... A_CHAN3_DUTY:
    case A_INTE:
    case A_INTF:
        value = s->regs[reg / 4];
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: bad offset 0x%04" HWADDR_PRIx
                      "\n", __func__, offset);
        break;
    }

    trace_rp1_pwm_read(DEVICE(s)->canonical_path, offset, value);
    return value;
}

/* The settings that wait for SET_UPDATE, so as to change together */
static void rp1_pwm_set_update(RP1PWMState *s)
{
    s->enabled = FIELD_EX32(s->regs[R_GLOBAL_CTRL], GLOBAL_CTRL, CHAN_EN);
    s->common_range = s->regs[R_COMMON_RANGE];
    for (unsigned n = 0; n < RP1_PWM_NUM_CHANNELS; n++) {
        s->ctrl[n] = s->regs[rp1_pwm_chan_reg(n, CHAN_CTRL)];
        trace_rp1_pwm_update(DEVICE(s)->canonical_path, n, rp1_pwm_duty(s, n));
    }
}

static void rp1_pwm_write(void *opaque, hwaddr offset, uint64_t value,
                          unsigned size)
{
    RP1PWMState *s = RP1_PWM(opaque);
    hwaddr reg = rp1_atomic_reg(offset);

    trace_rp1_pwm_write(DEVICE(s)->canonical_path, offset, value);
    if (reg < sizeof(s->regs)) {
        value = rp1_atomic_apply(rp1_atomic_op(offset), s->regs[reg / 4],
                                 value);
    }

    switch (reg) {
    case A_GLOBAL_CTRL:
        s->regs[R_GLOBAL_CTRL] = value & R_GLOBAL_CTRL_CHAN_EN_MASK;
        if (FIELD_EX32(value, GLOBAL_CTRL, SET_UPDATE)) {
            rp1_pwm_set_update(s);
        }
        break;
    case A_FIFO_CTRL:
        s->regs[R_FIFO_CTRL] = value & FIFO_CTRL_WMASK;
        break;
    case A_CHAN0_CTRL ... A_CHAN3_DUTY:
        if ((reg / 4 - R_CHAN0_CTRL) % CHAN_NUM_REGS == CHAN_CTRL) {
            value &= CHAN_CTRL_WMASK;
        }
        s->regs[reg / 4] = value;
        break;
    case A_COMMON_RANGE:
    case A_COMMON_DUTY:
    case A_DUTY_FIFO:
        s->regs[reg / 4] = value;
        break;
    case A_INTR:
        /* None of the bits a write clears is ever set */
        break;
    case A_INTE:
        if (value & INT_RELOAD) {
            qemu_log_mask(LOG_UNIMP, "%s: RELOAD interrupts are not "
                          "modelled\n", __func__);
        }
        /* fall through */
    case A_INTF:
        s->regs[reg / 4] = value & INT_MASK;
        rp1_pwm_update_irq(s);
        break;
    case A_INTS:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: write to read-only register 0x%04"
                      HWADDR_PRIx "\n", __func__, offset);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: bad offset 0x%04" HWADDR_PRIx
                      "\n", __func__, offset);
        break;
    }
}

static const MemoryRegionOps rp1_pwm_ops = {
    .read = rp1_pwm_read,
    .write = rp1_pwm_write,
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

static void rp1_pwm_get_duty(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    uint32_t value = rp1_pwm_duty(RP1_PWM(obj), (uintptr_t)opaque);

    visit_type_uint32(v, name, &value, errp);
}

static void rp1_pwm_reset_hold(Object *obj, ResetType type)
{
    RP1PWMState *s = RP1_PWM(obj);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[R_FIFO_CTRL] = 2 << R_FIFO_CTRL_DWELL_TIME_SHIFT;
    s->enabled = 0;
    s->common_range = 0;
    for (unsigned n = 0; n < RP1_PWM_NUM_CHANNELS; n++) {
        s->ctrl[n] = R_CHAN_CTRL_FIFO_POP_MASK_MASK;
        s->regs[rp1_pwm_chan_reg(n, CHAN_CTRL)] = s->ctrl[n];
    }
}

static void rp1_pwm_reset_exit(Object *obj, ResetType type)
{
    rp1_pwm_update_irq(RP1_PWM(obj));
}

static void rp1_pwm_init(Object *obj)
{
    RP1PWMState *s = RP1_PWM(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &rp1_pwm_ops, s, "rp1.pwm",
                          RP1_PWM_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
}

static const VMStateDescription vmstate_rp1_pwm = {
    .name = TYPE_RP1_PWM,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, RP1PWMState, RP1_PWM_NUM_REGS),
        VMSTATE_UINT32(enabled, RP1PWMState),
        VMSTATE_UINT32_ARRAY(ctrl, RP1PWMState, RP1_PWM_NUM_CHANNELS),
        VMSTATE_UINT32(common_range, RP1PWMState),
        VMSTATE_END_OF_LIST()
    }
};

static void rp1_pwm_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = rp1_pwm_reset_hold;
    rc->phases.exit = rp1_pwm_reset_exit;
    dc->vmsd = &vmstate_rp1_pwm;
    dc->desc = "Raspberry Pi RP1 pulse-width modulator";

    for (uintptr_t i = 0; i < RP1_PWM_NUM_CHANNELS; i++) {
        g_autofree char *name = g_strdup_printf("duty%u", (unsigned)i);

        object_class_property_add(klass, name, "uint32", &uint32_type_info,
                                  rp1_pwm_get_duty, NULL, NULL, (void *)i);
        object_class_property_set_description(klass, name,
            "The share of the time a channel's output is high, in parts per "
            "million");
    }
}

static const TypeInfo rp1_pwm_types[] = {
    {
        .name           = TYPE_RP1_PWM,
        .parent         = TYPE_SYS_BUS_DEVICE,
        .instance_size  = sizeof(RP1PWMState),
        .instance_init  = rp1_pwm_init,
        .class_init     = rp1_pwm_class_init,
    },
};

DEFINE_TYPES(rp1_pwm_types)
