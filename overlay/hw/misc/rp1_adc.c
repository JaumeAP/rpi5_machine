/*
 * Raspberry Pi RP1 analogue-to-digital converter
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A 12-bit converter with five inputs: four of the chip's pins, and its
 * temperature sensor. The "input0" to "input3" and "temperature" properties
 * set what it measures, and qom-set changes them at run time.
 *
 * A single conversion ends at once. Free-running ones take the time the
 * registers ask for, on the virtual clock; the model works them out when
 * something looks at them, and sets a timer only for the interrupt.
 *
 * Sources: the RP1 peripherals datasheet has no more than the block's
 * address, its inputs and its rate (section 1), so the registers are those
 * of drivers/hwmon/rp1-adc.c in raspberrypi/linux rpi-6.18.y, which also
 * has the sensor's formula. They are an RP2040's, whose datasheet (section
 * 4.9) says what the driver leaves open.
 * Unverified (PLAN.md P35): that the RP1's behave as an RP2040's.
 */

#include "qemu/osdep.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "qapi/visitor.h"
#include "hw/core/irq.h"
#include "hw/core/registerfields.h"
#include "hw/misc/rp1_adc.h"
#include "hw/misc/rp1_atomic.h"
#include "migration/vmstate.h"
#include "trace.h"

REG32(CS,       0x00)
    FIELD(CS, EN, 0, 1)
    FIELD(CS, TS_EN, 1, 1)
    FIELD(CS, START_ONCE, 2, 1)
    FIELD(CS, START_MANY, 3, 1)
    FIELD(CS, READY, 8, 1)
    FIELD(CS, AINSEL, 12, 3)
    FIELD(CS, RROBIN, 16, 5)
/* Conversions do not fail: ERR and ERR_STICKY read as 0 */
#define CS_WMASK        (R_CS_EN_MASK | R_CS_TS_EN_MASK | \
                         R_CS_START_MANY_MASK | R_CS_AINSEL_MASK | \
                         R_CS_RROBIN_MASK)
REG32(RESULT,   0x04)
REG32(FCS,      0x08)
    FIELD(FCS, EN, 0, 1)
    FIELD(FCS, SHIFT, 1, 1)
    FIELD(FCS, ERR, 2, 1)
    FIELD(FCS, DREQ_EN, 3, 1)
    FIELD(FCS, EMPTY, 8, 1)
    FIELD(FCS, FULL, 9, 1)
    FIELD(FCS, UNDER, 10, 1)
    FIELD(FCS, OVER, 11, 1)
    FIELD(FCS, LEVEL, 16, 4)
    FIELD(FCS, THRESH, 24, 4)
#define FCS_WMASK       (R_FCS_EN_MASK | R_FCS_SHIFT_MASK | R_FCS_ERR_MASK | \
                         R_FCS_DREQ_EN_MASK | R_FCS_THRESH_MASK)
#define FCS_W1CMASK     (R_FCS_UNDER_MASK | R_FCS_OVER_MASK)
REG32(FIFO,     0x0c)
REG32(DIV,      0x10)
    FIELD(DIV, FRAC, 0, 8)
    FIELD(DIV, INT, 8, 16)
#define DIV_WMASK       (R_DIV_FRAC_MASK | R_DIV_INT_MASK)
REG32(INTR,     0x14)
REG32(INTE,     0x18)
REG32(INTF,     0x1c)
REG32(INTS,     0x20)
#define INT_FIFO        BIT(0)

#define CHANNEL_TEMPERATURE     RP1_ADC_NUM_INPUTS

#define CODE_MAX                0xfff

/* The reference voltage, "vref-supply" in the device tree */
#define VREF_MV                 3300

/* clk_adc's 50 MHz, which Linux asks for; 96 of its cycles a conversion */
#define CLK_PERIOD_NS           20
#define CONVERSION_CYCLES       96

/* Well inside what the converter can tell apart */
#define TEMPERATURE_MIN         (-100000)
#define TEMPERATURE_MAX         200000
#define DEFAULT_TEMPERATURE     25000

static uint32_t rp1_adc_code(int64_t uv)
{
    int64_t vref = VREF_MV * 1000;

    return CLAMP((uv * CODE_MAX + vref / 2) / vref, 0, CODE_MAX);
}

/* What the selected input converts to */
static uint32_t rp1_adc_sample(RP1ADCState *s)
{
    unsigned channel = FIELD_EX32(s->cs, CS, AINSEL);

    if (channel < RP1_ADC_NUM_INPUTS) {
        return rp1_adc_code((int64_t)s->input[channel] * 1000);
    }
    if (channel == CHANNEL_TEMPERATURE && FIELD_EX32(s->cs, CS, TS_EN)) {
        /* 0.706 V at 27 degrees C, and 1.721 mV less for each degree more */
        return rp1_adc_code(706000 -
                            ((int64_t)s->temperature - 27000) * 1721 / 1000);
    }
    return 0;
}

static bool rp1_adc_running(RP1ADCState *s)
{
    return FIELD_EX32(s->cs, CS, EN) && FIELD_EX32(s->cs, CS, START_MANY);
}

/* The time between two conversions, in 256ths of a nanosecond */
static uint32_t rp1_adc_period(RP1ADCState *s)
{
    uint32_t cycles = 0x100 + s->div;       /* 256ths */

    if (!FIELD_EX32(s->div, DIV, INT)) {
        cycles = 0;
    }
    return MAX(cycles, CONVERSION_CYCLES << 8) * CLK_PERIOD_NS;
}

static void rp1_adc_convert(RP1ADCState *s)
{
    uint32_t rrobin = FIELD_EX32(s->cs, CS, RROBIN);

    s->result = rp1_adc_sample(s);
    if (FIELD_EX32(s->fcs, FCS, EN)) {
        if (s->level < RP1_ADC_FIFO_DEPTH) {
            s->fifo[s->level++] = s->result >>
                                  (FIELD_EX32(s->fcs, FCS, SHIFT) ? 4 : 0);
        } else {
            s->fcs |= R_FCS_OVER_MASK;
        }
    }

    /* The next input with a bit in RROBIN, after this one */
    if (rrobin) {
        unsigned channel = FIELD_EX32(s->cs, CS, AINSEL);

        do {
            channel = (channel + 1) % (RP1_ADC_NUM_INPUTS + 1);
        } while (!extract32(rrobin, channel, 1));
        s->cs = FIELD_DP32(s->cs, CS, AINSEL, channel);
    }
}

/* Do the free-running conversions that have ended by now */
static void rp1_adc_run(RP1ADCState *s)
{
    uint64_t total, pending;
    unsigned round;

    if (!rp1_adc_running(s)) {
        return;
    }
    total = muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->start_ns,
                     256, rp1_adc_period(s));
    pending = total - s->done;
    s->done = total;

    /*
     * The inputs have not changed since the last call, so once the FIFO has
     * overflowed only the round robin moves: leave whole rounds of it out
     */
    round = MAX(ctpop32(FIELD_EX32(s->cs, CS, RROBIN)), 1);
    if (pending > 4 * RP1_ADC_FIFO_DEPTH) {
        pending -= QEMU_ALIGN_DOWN(pending - 4 * RP1_ADC_FIFO_DEPTH, round);
    }
    while (pending--) {
        rp1_adc_convert(s);
    }
}

static uint32_t rp1_adc_intr(RP1ADCState *s)
{
    return s->level && s->level >= FIELD_EX32(s->fcs, FCS, THRESH) ?
           INT_FIFO : 0;
}

static uint32_t rp1_adc_ints(RP1ADCState *s)
{
    return (rp1_adc_intr(s) & s->inte) | s->intf;
}

static void rp1_adc_update(RP1ADCState *s)
{
    uint32_t want = MAX(FIELD_EX32(s->fcs, FCS, THRESH), 1);

    qemu_set_irq(s->irq, !!rp1_adc_ints(s));

    if (rp1_adc_running(s) && FIELD_EX32(s->fcs, FCS, EN) && s->inte &&
        s->level < want && want <= RP1_ADC_FIFO_DEPTH) {
        uint64_t ns = muldiv64(s->done + want - s->level, rp1_adc_period(s),
                               256);

        timer_mod(s->timer, s->start_ns + ns + 1);
    } else {
        timer_del(s->timer);
    }
}

static void rp1_adc_timer(void *opaque)
{
    RP1ADCState *s = RP1_ADC(opaque);

    rp1_adc_run(s);
    rp1_adc_update(s);
}

/* Count the free-running conversions from now on */
static void rp1_adc_restart(RP1ADCState *s)
{
    s->start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->done = 0;
}

static uint64_t rp1_adc_read(void *opaque, hwaddr offset, unsigned size)
{
    RP1ADCState *s = RP1_ADC(opaque);
    uint32_t value = 0;

    rp1_adc_run(s);

    switch (rp1_atomic_reg(offset)) {
    case A_CS:
        value = FIELD_DP32(s->cs, CS, READY,
                           FIELD_EX32(s->cs, CS, EN) && !rp1_adc_running(s));
        break;
    case A_RESULT:
        value = s->result;
        break;
    case A_FCS:
        value = FIELD_DP32(s->fcs, FCS, LEVEL, s->level);
        value = FIELD_DP32(value, FCS, EMPTY, !s->level);
        value = FIELD_DP32(value, FCS, FULL, s->level == RP1_ADC_FIFO_DEPTH);
        break;
    case A_FIFO:
        if (s->level) {
            value = s->fifo[0];
        }
        if (rp1_atomic_op(offset) == RP1_ATOMIC_XOR) {
            break;
        }
        if (s->level) {
            s->level--;
            memmove(s->fifo, s->fifo + 1, s->level * sizeof(s->fifo[0]));
        } else {
            s->fcs |= R_FCS_UNDER_MASK;
        }
        break;
    case A_DIV:
        value = s->div;
        break;
    case A_INTR:
        value = rp1_adc_intr(s);
        break;
    case A_INTE:
        value = s->inte;
        break;
    case A_INTF:
        value = s->intf;
        break;
    case A_INTS:
        value = rp1_adc_ints(s);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: bad offset 0x%04" HWADDR_PRIx
                      "\n", __func__, offset);
        break;
    }

    rp1_adc_update(s);
    trace_rp1_adc_read(offset, value);
    return value;
}

static void rp1_adc_write(void *opaque, hwaddr offset, uint64_t value,
                          unsigned size)
{
    RP1ADCState *s = RP1_ADC(opaque);
    RP1Atomic op = rp1_atomic_op(offset);
    bool running;

    trace_rp1_adc_write(offset, value);
    rp1_adc_run(s);
    running = rp1_adc_running(s);

    switch (rp1_atomic_reg(offset)) {
    case A_CS:
        value = rp1_atomic_apply(op, s->cs, value);
        s->cs = value & CS_WMASK;
        if (!running && rp1_adc_running(s)) {
            rp1_adc_restart(s);
        }
        if (FIELD_EX32(value, CS, START_ONCE) && FIELD_EX32(s->cs, CS, EN) &&
            !rp1_adc_running(s)) {
            rp1_adc_convert(s);
        }
        break;
    case A_FCS:
        if (op != RP1_ATOMIC_CLR) {
            s->fcs &= ~(value & FCS_W1CMASK);
        }
        s->fcs = (s->fcs & FCS_W1CMASK) |
                 (rp1_atomic_apply(op, s->fcs, value) & FCS_WMASK);
        break;
    case A_DIV:
        s->div = rp1_atomic_apply(op, s->div, value) & DIV_WMASK;
        rp1_adc_restart(s);
        break;
    case A_INTE:
        s->inte = rp1_atomic_apply(op, s->inte, value) & INT_FIFO;
        break;
    case A_INTF:
        s->intf = rp1_atomic_apply(op, s->intf, value) & INT_FIFO;
        break;
    case A_RESULT:
    case A_FIFO:
    case A_INTR:
    case A_INTS:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: write to read-only register 0x%04"
                      HWADDR_PRIx "\n", __func__, offset);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: bad offset 0x%04" HWADDR_PRIx
                      "\n", __func__, offset);
        break;
    }

    rp1_adc_update(s);
}

static const MemoryRegionOps rp1_adc_ops = {
    .read = rp1_adc_read,
    .write = rp1_adc_write,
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

static void rp1_adc_get_temperature(Object *obj, Visitor *v, const char *name,
                                    void *opaque, Error **errp)
{
    int64_t value = RP1_ADC(obj)->temperature;

    visit_type_int(v, name, &value, errp);
}

static void rp1_adc_set_temperature(Object *obj, Visitor *v, const char *name,
                                    void *opaque, Error **errp)
{
    RP1ADCState *s = RP1_ADC(obj);
    int64_t value;

    if (!visit_type_int(v, name, &value, errp)) {
        return;
    }
    if (value < TEMPERATURE_MIN || value > TEMPERATURE_MAX) {
        error_setg(errp, "temperature %" PRId64 " is out of the sensor's "
                   "range, %d to %d millidegrees Celsius", value,
                   TEMPERATURE_MIN, TEMPERATURE_MAX);
        return;
    }
    rp1_adc_run(s);
    s->temperature = value;
}

static void rp1_adc_get_input(Object *obj, Visitor *v, const char *name,
                              void *opaque, Error **errp)
{
    uint32_t value = RP1_ADC(obj)->input[(uintptr_t)opaque];

    visit_type_uint32(v, name, &value, errp);
}

static void rp1_adc_set_input(Object *obj, Visitor *v, const char *name,
                              void *opaque, Error **errp)
{
    RP1ADCState *s = RP1_ADC(obj);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (value > VREF_MV) {
        error_setg(errp, "%s of %" PRIu32 " mV is above the reference "
                   "voltage, %d mV", name, value, VREF_MV);
        return;
    }
    rp1_adc_run(s);
    s->input[(uintptr_t)opaque] = value;
}

static void rp1_adc_reset_hold(Object *obj, ResetType type)
{
    RP1ADCState *s = RP1_ADC(obj);

    s->cs = 0;
    s->result = 0;
    s->fcs = 0;
    s->div = 0;
    s->inte = 0;
    s->intf = 0;
    s->level = 0;
    s->start_ns = 0;
    s->done = 0;
    memset(s->fifo, 0, sizeof(s->fifo));
    timer_del(s->timer);
}

static void rp1_adc_reset_exit(Object *obj, ResetType type)
{
    qemu_set_irq(RP1_ADC(obj)->irq, 0);
}

static void rp1_adc_init(Object *obj)
{
    RP1ADCState *s = RP1_ADC(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    s->temperature = DEFAULT_TEMPERATURE;
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, rp1_adc_timer, s);
    memory_region_init_io(&s->iomem, obj, &rp1_adc_ops, s, "rp1.adc",
                          RP1_ADC_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
}

static void rp1_adc_finalize(Object *obj)
{
    timer_free(RP1_ADC(obj)->timer);
}

/* Only what the properties and registers can hold comes in */
static int rp1_adc_post_load(void *opaque, int version_id)
{
    RP1ADCState *s = opaque;

    if (s->temperature < TEMPERATURE_MIN || s->temperature > TEMPERATURE_MAX ||
        s->level > RP1_ADC_FIFO_DEPTH || s->div & ~DIV_WMASK) {
        return -EINVAL;
    }
    for (int i = 0; i < RP1_ADC_NUM_INPUTS; i++) {
        if (s->input[i] > VREF_MV) {
            return -EINVAL;
        }
    }
    return 0;
}

static const VMStateDescription vmstate_rp1_adc = {
    .name = TYPE_RP1_ADC,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = rp1_adc_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(timer, RP1ADCState),
        VMSTATE_INT32(temperature, RP1ADCState),
        VMSTATE_UINT32_ARRAY(input, RP1ADCState, RP1_ADC_NUM_INPUTS),
        VMSTATE_UINT32(cs, RP1ADCState),
        VMSTATE_UINT32(result, RP1ADCState),
        VMSTATE_UINT32(fcs, RP1ADCState),
        VMSTATE_UINT32(div, RP1ADCState),
        VMSTATE_UINT32(inte, RP1ADCState),
        VMSTATE_UINT32(intf, RP1ADCState),
        VMSTATE_UINT16_ARRAY(fifo, RP1ADCState, RP1_ADC_FIFO_DEPTH),
        VMSTATE_UINT32(level, RP1ADCState),
        VMSTATE_INT64(start_ns, RP1ADCState),
        VMSTATE_UINT64(done, RP1ADCState),
        VMSTATE_END_OF_LIST()
    }
};

static void rp1_adc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = rp1_adc_reset_hold;
    rc->phases.exit = rp1_adc_reset_exit;
    dc->vmsd = &vmstate_rp1_adc;
    dc->desc = "Raspberry Pi RP1 analogue-to-digital converter";

    object_class_property_add(klass, "temperature", "int", &int_type_info,
                              rp1_adc_get_temperature,
                              rp1_adc_set_temperature, NULL, NULL);
    object_class_property_set_description(klass, "temperature",
        "The chip's temperature, in millidegrees Celsius");
    for (uintptr_t i = 0; i < RP1_ADC_NUM_INPUTS; i++) {
        g_autofree char *name = g_strdup_printf("input%u", (unsigned)i);

        object_class_property_add(klass, name, "uint32", &uint32_type_info,
                                  rp1_adc_get_input, rp1_adc_set_input, NULL,
                                  (void *)i);
        object_class_property_set_description(klass, name,
            "An external input's voltage, in millivolts");
    }
}

static const TypeInfo rp1_adc_types[] = {
    {
        .name               = TYPE_RP1_ADC,
        .parent             = TYPE_SYS_BUS_DEVICE,
        .instance_size      = sizeof(RP1ADCState),
        .instance_init      = rp1_adc_init,
        .instance_finalize  = rp1_adc_finalize,
        .class_init         = rp1_adc_class_init,
    },
};

DEFINE_TYPES(rp1_adc_types)
